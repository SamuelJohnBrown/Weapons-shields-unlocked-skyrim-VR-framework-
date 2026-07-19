#include "2hWeaponsEitherHand.h"

#include "HandEquipIntent.h"
#include "ShieldMainHandLog.h"
#include "ShoulderHolster.h"
#include "WeaponThrowDetect.h"
#include "config.h"
#include "swapdropandholdreduxinterface001.h"

#include "skse64/GameData.h"
#include "skse64/GameEvents.h"
#include "skse64/GameExtraData.h"
#include "skse64/GameForms.h"
#include "skse64/GameMenus.h"
#include "skse64/GameObjects.h"
#include "skse64/GameReferences.h"
#include "skse64/GameRTTI.h"
#include "skse64/gamethreads.h"
#include "skse64/GameVR.h"
#include "skse64/NiNodes.h"
#include "skse64/NiObjects.h"
#include "skse64/Hooks_Gameplay.h"
#include "skse64/PapyrusActor.h"
#include "skse64/PapyrusVM.h"
#include "skse64/PluginAPI.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include <Windows.h>

namespace BarebonesVR
{
	extern SKSETaskInterface* g_task;

	// SKSE GetPluginInfo (wired in main.cpp's SKSEPlugin_Load). Lets us detect another SKSE plugin
	// by the name it reports in SKSEPlugin_Query, in addition to a raw module/DLL check.
	const PluginInfo* (*g_getPluginInfo)(const char* name) = nullptr;

	// When FalseEdgeVR.dll is present in the load order it owns the 2H weapon experience, so we disable
	// our own 2H (greatsword / warhammer / battleaxe) proxy system and leave only the shield proxies.
	// Mirrors how Fake Edge VR auto-enables/disables its 2H tracking based on 2hWeaponsUnlocked.
	bool g_twoHandedProxiesDisabled = false;

	namespace
	{
		bool IsSksePluginDllLoaded(const char* dllFileName)
		{
			HMODULE module = GetModuleHandleA(dllFileName);
			return module && GetProcAddress(module, "SKSEPlugin_Query");
		}
	}

	bool IsFalseEdgeVRPresent()
	{
		static const char* kDllNames[] = {
			"FalseEdgeVR.dll",
			"FakeEdgeVR.dll",
		};

		for (const char* dllName : kDllNames)
		{
			if (IsSksePluginDllLoaded(dllName))
			{
				return true;
			}
		}

		if (g_getPluginInfo)
		{
			static const char* kPluginNames[] = {
				"FalseEdgeVR",
				"FakeEdgeVR",
			};

			for (const char* pluginName : kPluginNames)
			{
				if (g_getPluginInfo(pluginName))
				{
					return true;
				}
			}
		}

		return false;
	}

	namespace
	{
		// The proxy 2H weapons live in the same plugin as the shield proxies (Weapon Unlocked VR.esp):
		//   greatsword proxy 0x04015C70 -> base 0x015C70
		//   warhammer  proxy 0x04015C72 -> base 0x015C72
		constexpr const char* kProxyPlugin = "Weapon Unlocked VR.esp";

		// Shared co-save record version for the per-weapon "original form the proxy stands in for"
		// record. The record TYPE differs per weapon (see the contexts below).
		const UInt32 kProxyRecordVersion = 1;

		// ~1 second settle (at 90fps) after the proxy reports worn before we touch inventory. Counted
		// in frames and re-queued one-per-frame so it never blocks/freezes the game thread.
		constexpr int kConvertSettleFrames = 90;

		// Frames to wait AFTER issuing a pre-removal UnequipItem for a still-worn item before removing
		// it from inventory. UnequipItem goes through the engine's deferred equip queue, so the worn
		// flag does NOT clear on the frame we call it - removing the item on that same frame frees an
		// ExtraDataList the equip/biped job thread is still reading (use-after-free CTD on the
		// Job_Particles/BSJobs thread, confirmed by crash log: removal logged with worn=1 followed by
		// an access violation in the equip pipeline).
		constexpr int kWornClearWaitFrames = 30;

		// After a Swap Drop grab, moreHUD can keep reading the grabbed world ref while correlating it
		// with the player's inventory entry for the same base form. Soft-hiding (countDelta=0) during
		// that window leaves moreHUD with a null inventory snapshot (RBX=0 CTD). Wait for crosshair to
		// leave the grabbed ref / base form before hiding the original.
		constexpr int kCrosshairClearMaxWaitFrames = 300;

		// Set by the SDHR grab intercept when a world ref is grabbed; consumed by ScheduleConvertInventory.
		UInt32 s_swapDropPendingGrabRefId = 0;

		// After an SDHR trigger-hold drop of a 2H proxy, map the world drop back to the original weapon
		// so a later grab can run the proxy pipeline. Cleared once consumed (or superseded).
		UInt32 s_swapDropDroppedRefId = 0;
		UInt32 s_swapDropDroppedProxyFormId = 0;
		UInt32 s_swapDropDroppedOriginalFormId = 0;

		void ClearSwapDropDroppedMapping()
		{
			s_swapDropDroppedRefId = 0;
			s_swapDropDroppedProxyFormId = 0;
			s_swapDropDroppedOriginalFormId = 0;
		}

		// SDHR skips ScheduleWeaponDrawMaintenance when our grab intercept returns true. Keep the weapon
		// drawn during the multi-step 2H proxy grab-equip pipeline (original equip -> proxy swap -> convert).
		bool s_swapDropGrabDrawMaintenance = false;
		bool s_swapDropGrabHadWorldRef = false;
		int s_grabEquip2HDrawMaintenanceFrames = 0;

		// Initial burst covers original equip + unequip; extended when the proxy lands and through convert.
		constexpr int kGrabEquip2HDrawMaintenanceInitialFrames = 60;
		constexpr int kGrabEquip2HDrawMaintenanceTailFrames = 30;

		void EnsurePlayerWeaponDrawn(PlayerCharacter* player)
		{
			if (!player)
			{
				return;
			}

			if (!player->actorState.IsWeaponDrawn())
			{
				player->DrawSheatheWeapon(true);
			}

			papyrusActor::QueueNiNodeUpdate(player);
		}

		bool ShouldAllowGrabEquip2HDrawMaintenance(PlayerCharacter* player)
		{
			if (!player)
			{
				return false;
			}

			const UInt32 movementFlags = player->actorState.flags04;
			if (movementFlags & ActorState::kState_Sneaking)
			{
				return false;
			}

			if (movementFlags & ActorState::kState_Swimming)
			{
				return false;
			}

			return true;
		}

		void ScheduleGrabEquip2HDrawMaintenance(int frames)
		{
			if (frames <= 0)
			{
				return;
			}

			if (frames > s_grabEquip2HDrawMaintenanceFrames)
			{
				s_grabEquip2HDrawMaintenanceFrames = frames;
			}
		}

		void BeginSwapDropGrabEquip2HDrawMaintenance(bool hadWorldGrabRef)
		{
			s_swapDropGrabDrawMaintenance = true;
			s_swapDropGrabHadWorldRef = hadWorldGrabRef;
			ScheduleGrabEquip2HDrawMaintenance(kGrabEquip2HDrawMaintenanceInitialFrames);

			PlayerCharacter* player = *g_thePlayer;
			if (player && ShouldAllowGrabEquip2HDrawMaintenance(player))
			{
				EnsurePlayerWeaponDrawn(player);
			}

			LOG_INFO("Weapon Unlocked VR: [swapdrop] 2H grab-equip draw maintenance started (%d frames%s)",
				kGrabEquip2HDrawMaintenanceInitialFrames,
				hadWorldGrabRef ? ", world-ref crosshair wait expected" : "");
		}

		void ExtendSwapDropGrabEquip2HDrawMaintenanceForProxyConvert()
		{
			if (!s_swapDropGrabDrawMaintenance)
			{
				return;
			}

			int extendFrames = kConvertSettleFrames + kGrabEquip2HDrawMaintenanceTailFrames;
			if (s_swapDropGrabHadWorldRef)
			{
				extendFrames += kCrosshairClearMaxWaitFrames;
			}

			ScheduleGrabEquip2HDrawMaintenance(extendFrames);
			LOG_INFO("Weapon Unlocked VR: [swapdrop] 2H grab-equip draw maintenance extended through proxy convert (%d frames)",
				extendFrames);
		}

		void FinishSwapDropGrabEquip2HDrawMaintenance()
		{
			if (!s_swapDropGrabDrawMaintenance)
			{
				return;
			}

			s_swapDropGrabDrawMaintenance = false;
			s_swapDropGrabHadWorldRef = false;
			ScheduleGrabEquip2HDrawMaintenance(kGrabEquip2HDrawMaintenanceTailFrames);
			LOG_INFO("Weapon Unlocked VR: [swapdrop] 2H grab-equip draw maintenance finishing (%d tail frames)",
				kGrabEquip2HDrawMaintenanceTailFrames);
		}

		bool IsMoreHudLoaded()
		{
			static bool s_checked = false;
			static bool s_loaded = false;
			if (!s_checked)
			{
				s_loaded = GetModuleHandleA("AHZmoreHUDPlugin.dll") != nullptr;
				s_checked = true;
			}
			return s_loaded;
		}

		InventoryEntryData* FindInventoryEntry(Actor* actor, TESForm* item);

		void EnsureInventoryEntryExtendData(InventoryEntryData* entry)
		{
			if (!entry || entry->extendDataList)
			{
				return;
			}

			entry->extendDataList = ExtendDataList::Create();
		}

		void EnsureInventoryEntryExtendData(Actor* actor, TESForm* item)
		{
			EnsureInventoryEntryExtendData(FindInventoryEntry(actor, item));
		}

		void AddCannotWearToAllExtraLists(InventoryEntryData* entry)
		{
			if (!entry || !entry->extendDataList)
			{
				return;
			}

			for (ExtendDataList::Iterator it = entry->extendDataList->Begin(); !it.End(); ++it)
			{
				BaseExtraList* extraList = it.Get();
				if (!extraList || extraList->GetByType(kExtraData_CannotWear))
				{
					continue;
				}
				extraList->Add(kExtraData_CannotWear, ExtraCannotWear::Create());
			}
		}

		// Papyrus ObjectReference.RemoveItem native (same address the shield path uses).
		typedef void(*_RemoveItem_Native)(VMClassRegistry* registry, UInt32 stackId, TESObjectREFR* akSource, TESForm* akItemToRemove, SInt32 aiCount, bool abSilent, TESObjectREFR* akOtherContainer);
		RelocAddr<_RemoveItem_Native> RemoveItem_Native(0x009D1190);

		void RemoveItemFromInventory(TESObjectREFR* target, TESForm* item, SInt32 count, bool silent)
		{
			if (!target || !item)
			{
				return;
			}
			RemoveItem_Native(nullptr, 0, target, item, count, silent, nullptr);
		}

		void AddItemToInventory(TESObjectREFR* target, TESForm* item, SInt32 count, bool silent)
		{
			if (!target || !item)
			{
				return;
			}
			VMClassRegistry* registry = (*g_skyrimVM) ? (*g_skyrimVM)->GetClassRegistry() : nullptr;
			AddItem_Native(registry, 0, target, item, count, silent);
		}

		bool IsItemWorn(Actor* actor, TESForm* item)
		{
			if (!actor || !item)
			{
				return false;
			}
			ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
				actor->extraData.GetByType(kExtraData_ContainerChanges));
			if (!containerChanges || !containerChanges->data)
			{
				return false;
			}
			InventoryEntryData* entryData = containerChanges->data->FindItemEntry(item);
			if (!entryData)
			{
				return false;
			}
			BaseExtraList* rl = nullptr;
			BaseExtraList* ll = nullptr;
			entryData->GetExtraWornBaseLists(&rl, &ll);
			return rl != nullptr || ll != nullptr;
		}

		bool IsItemInInventory(Actor* actor, TESForm* item)
		{
			if (!actor || !item)
			{
				return false;
			}
			ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
				actor->extraData.GetByType(kExtraData_ContainerChanges));
			if (!containerChanges || !containerChanges->data)
			{
				return false;
			}
			InventoryEntryData* entryData = containerChanges->data->FindItemEntry(item);
			return entryData != nullptr && entryData->countDelta > 0;
		}

		// Last-resort cleanup for an inventory entry whose Worn/WornLeft extras the engine refuses to
		// clear (UnequipItem no-ops on records it doesn't consider equipped, so the stale flags persist
		// forever). Unlinks the stale ExtraWorn/ExtraWornLeft nodes so the entry no longer reports worn
		// and a subsequent RemoveItem can never free an extra list still flagged as live-worn. Only call
		// this after the equip queue has had kWornClearWaitFrames to drain, so nothing is still reading
		// the entry. The unlinked nodes are intentionally leaked (they're tiny) rather than freed, in
		// case anything still holds a raw pointer to them.
		void StripStaleWornExtras(Actor* actor, TESForm* item)
		{
			if (!actor || !item)
			{
				return;
			}
			ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
				actor->extraData.GetByType(kExtraData_ContainerChanges));
			if (!containerChanges || !containerChanges->data)
			{
				return;
			}
			InventoryEntryData* entryData = containerChanges->data->FindItemEntry(item);
			if (!entryData)
			{
				return;
			}
			BaseExtraList* rl = nullptr;
			BaseExtraList* ll = nullptr;
			entryData->GetExtraWornBaseLists(&rl, &ll);
			if (rl)
			{
				rl->Remove(kExtraData_Worn, rl->GetByType(kExtraData_Worn));
			}
			if (ll)
			{
				ll->Remove(kExtraData_WornLeft, ll->GetByType(kExtraData_WornLeft));
			}
		}

		InventoryEntryData* FindInventoryEntry(Actor* actor, TESForm* item)
		{
			if (!actor || !item)
			{
				return nullptr;
			}
			ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
				actor->extraData.GetByType(kExtraData_ContainerChanges));
			if (!containerChanges || !containerChanges->data)
			{
				return nullptr;
			}
			return containerChanges->data->FindItemEntry(item);
		}

		// While a proxy stands in for a 2H weapon, hide the real record by zeroing countDelta instead
		// of calling RemoveItem. RemoveItem destroys the InventoryEntryData / extendDataList, but
		// PlayerCharacter::Update (and the equip/biped pipeline) can keep stale pointers to those
		// extra lists for many frames after a same-slot swap - freeing them causes UAF CTDs on the
		// main thread (confirmed: crash in BSExtraDataList::GetExtraDataWithoutLocking on the original
		// weapon form after convert logged worn=0 and RemoveItem).
		bool SoftHideInventoryEntry(Actor* actor, TESForm* item)
		{
			InventoryEntryData* entry = FindInventoryEntry(actor, item);
			if (!entry || entry->countDelta <= 0)
			{
				return false;
			}
			entry->countDelta = 0;
			return true;
		}

		bool RestoreSoftHiddenInventoryEntry(Actor* actor, TESForm* item)
		{
			InventoryEntryData* entry = FindInventoryEntry(actor, item);
			if (!entry || entry->countDelta > 0)
			{
				return false;
			}
			entry->countDelta = 1;
			return true;
		}

		// moreHUD dereferences inventory entry/extra-list pointers when building HUD item cards.
		// countDelta=0 soft-hide leaves a valid entry but breaks that lookup (RBX=0 CTD). Keep the
		// entry visible (countDelta unchanged) and mark every extra list CannotWear instead.
		bool SuppressOriginalInventoryEntryForMoreHud(Actor* actor, TESForm* item)
		{
			InventoryEntryData* entry = FindInventoryEntry(actor, item);
			if (!entry || entry->countDelta <= 0)
			{
				return false;
			}

			EnsureInventoryEntryExtendData(entry);
			AddCannotWearToAllExtraLists(entry);
			return true;
		}

		bool RestoreSuppressedInventoryEntryForMoreHud(Actor* actor, TESForm* item)
		{
			InventoryEntryData* entry = FindInventoryEntry(actor, item);
			if (!entry || !entry->extendDataList)
			{
				return false;
			}

			bool removedAny = false;
			for (ExtendDataList::Iterator it = entry->extendDataList->Begin(); !it.End(); ++it)
			{
				BaseExtraList* extraList = it.Get();
				if (!extraList)
				{
					continue;
				}
				BSExtraData* cannotWear = extraList->GetByType(kExtraData_CannotWear);
				if (cannotWear)
				{
					extraList->Remove(kExtraData_CannotWear, cannotWear);
					removedAny = true;
				}
			}
			return removedAny;
		}

		bool RestoreHiddenInventoryEntry(Actor* actor, TESForm* item)
		{
			if (RestoreSoftHiddenInventoryEntry(actor, item))
			{
				return true;
			}
			return RestoreSuppressedInventoryEntryForMoreHud(actor, item);
		}

		bool HideOriginalInventoryEntryWhileProxyActive(Actor* actor, TESForm* item)
		{
			if (IsMoreHudLoaded())
			{
				return SuppressOriginalInventoryEntryForMoreHud(actor, item);
			}
			return SoftHideInventoryEntry(actor, item);
		}

		bool IsCrosshairOnGrabbedItem(UInt32 grabRefId, TESForm* itemForm)
		{
			TESObjectREFR* crosshair = Hooks_Gameplay_GetCrosshairRef();
			if (!crosshair)
			{
				return false;
			}

			if (grabRefId != 0 && crosshair->formID == grabRefId)
			{
				return true;
			}

			return itemForm && crosshair->baseForm == itemForm;
		}

		void RefreshPlayerInventoryView(Actor* actor)
		{
			if (actor)
			{
				papyrusActor::QueueNiNodeUpdate(actor);
			}
		}

		void RestoreOriginalWeaponToInventory(Actor* actor, TESObjectREFR* actorRef, TESForm* weaponForm, const char* tag, UInt32 weaponFormId, const char* context)
		{
			if (!actor || !weaponForm)
			{
				return;
			}
			if (RestoreHiddenInventoryEntry(actor, weaponForm))
			{
				LOG_INFO("Weapon Unlocked VR: [%s] %s: restored hidden weapon %08X to inventory", tag, context, weaponFormId);
			}
			else if (!IsItemInInventory(actor, weaponForm))
			{
				LOG_INFO("Weapon Unlocked VR: [%s] %s: adding weapon %08X back to inventory", tag, context, weaponFormId);
				AddItemToInventory(actorRef, weaponForm, 1, true);
			}
		}

		const char* GetFormName(TESForm* form)
		{
			TESFullName* fullName = form ? DYNAMIC_CAST(form, TESForm, TESFullName) : nullptr;
			const char* name = fullName ? fullName->GetName() : nullptr;
			return (name && name[0] != '\0') ? name : "<unnamed>";
		}

		// The model (.nif) path a weapon renders with. Weapons use a single MODL for both the
		// first- and third-person held model, stored on the weapon's TESModelTextureSwap.
		std::string GetWeaponModelPath(TESObjectWEAP* weapon)
		{
			if (!weapon)
			{
				return std::string();
			}
			const char* path = weapon->texSwap.GetModelName();
			return (path && path[0] != '\0') ? std::string(path) : std::string();
		}

		// True only for 2H greatswords (kType_TwoHandSword). 2H axes/maces/bows are intentionally
		// excluded so this matches "greatsword" specifically.
		bool IsGreatsword(TESForm* form)
		{
			if (!form || form->formType != kFormType_Weapon)
			{
				return false;
			}

			TESObjectWEAP* weapon = DYNAMIC_CAST(form, TESForm, TESObjectWEAP);
			if (!weapon)
			{
				return false;
			}

			return weapon->gameData.type == TESObjectWEAP::GameData::kType_TwoHandSword;
		}

		// True only for 2H warhammers. Warhammers share the TwoHandAxe animation type with
		// battleaxes, so we distinguish them via the WeapTypeWarhammer keyword (same editor id the
		// game uses on vanilla warhammer records).
		bool IsWarhammer(TESForm* form)
		{
			if (!form || form->formType != kFormType_Weapon)
			{
				return false;
			}

			TESObjectWEAP* weapon = DYNAMIC_CAST(form, TESForm, TESObjectWEAP);
			if (!weapon || weapon->gameData.type != TESObjectWEAP::GameData::kType_TwoHandAxe)
			{
				return false;
			}

			const BGSKeywordForm& kf = weapon->keyword;
			for (UInt32 i = 0; i < kf.numKeywords; ++i)
			{
				BGSKeyword* kw = kf.keywords ? kf.keywords[i] : nullptr;
				if (!kw)
				{
					continue;
				}
				const char* keywordId = kw->keyword.c_str();
				if (keywordId && _stricmp(keywordId, "WeapTypeWarhammer") == 0)
				{
					return true;
				}
			}

			return false;
		}

		// True only for 2H battleaxes. Battleaxes share the TwoHandAxe animation type with warhammers,
		// so we distinguish them via the WeapTypeBattleaxe keyword (same editor id the game uses on
		// vanilla battleaxe records).
		bool IsBattleaxe(TESForm* form)
		{
			if (!form || form->formType != kFormType_Weapon)
			{
				return false;
			}

			TESObjectWEAP* weapon = DYNAMIC_CAST(form, TESForm, TESObjectWEAP);
			if (!weapon || weapon->gameData.type != TESObjectWEAP::GameData::kType_TwoHandAxe)
			{
				return false;
			}

			const BGSKeywordForm& kf = weapon->keyword;
			for (UInt32 i = 0; i < kf.numKeywords; ++i)
			{
				BGSKeyword* kw = kf.keywords ? kf.keywords[i] : nullptr;
				if (!kw)
				{
					continue;
				}
				const char* keywordId = kw->keyword.c_str();
				if (keywordId && _stricmp(keywordId, "WeapTypeBattleaxe") == 0)
				{
					return true;
				}
			}

			return false;
		}

		// Resolve the enchantment a weapon effectively carries. A player-applied enchantment lives on
		// the inventory item's extra list (ExtraEnchantment) and takes precedence; otherwise the base
		// record's own enchantment (e.g. "Iron Greatsword of Cold") is used. Returns the casting type
		// to stamp on the proxy (weapon hit enchants are fire-and-forget; copy the base record's type
		// when the source is base-enchanted so we match the author's intent exactly).
		EnchantmentItem* ResolveWeaponEnchantment(Actor* actor, TESForm* weapForm, UInt16* outMaxCharge,
			TESEnchantableForm::CastingType16* outCasting)
		{
			if (outMaxCharge) *outMaxCharge = 0;
			if (outCasting) *outCasting = TESEnchantableForm::CastingType16::kFireAndForget;

			TESObjectWEAP* weapon = weapForm ? DYNAMIC_CAST(weapForm, TESForm, TESObjectWEAP) : nullptr;
			if (!weapon)
			{
				return nullptr;
			}

			// Player/inventory enchantment first (overrides the base record).
			if (actor)
			{
				ExtraContainerChanges* cc = static_cast<ExtraContainerChanges*>(
					actor->extraData.GetByType(kExtraData_ContainerChanges));
				if (cc && cc->data)
				{
					InventoryEntryData* entry = cc->data->FindItemEntry(weapForm);
					if (entry && entry->extendDataList)
					{
						for (UInt32 i = 0; i < entry->extendDataList->Count(); ++i)
						{
							BaseExtraList* xl = entry->extendDataList->GetNthItem(i);
							if (!xl)
							{
								continue;
							}
							ExtraEnchantment* xEnch = static_cast<ExtraEnchantment*>(xl->GetByType(kExtraData_Enchantment));
							if (xEnch && xEnch->enchant)
							{
								if (outMaxCharge) *outMaxCharge = xEnch->maxCharge;
								if (outCasting) *outCasting = TESEnchantableForm::CastingType16::kFireAndForget;
								return xEnch->enchant;
							}
						}
					}
				}
			}

			// Base record enchantment.
			if (weapon->enchantable.enchantment)
			{
				if (outMaxCharge) *outMaxCharge = weapon->enchantable.maxCharge;
				if (outCasting) *outCasting = weapon->enchantable.castingType;
				return weapon->enchantable.enchantment;
			}

			return nullptr;
		}

		// One self-contained 2H-weapon-type proxy pipeline (config + per-type runtime state). The
		// greatsword and warhammer instances run the EXACT same logic; only the proxy form, the
		// main-hand animation type, the log tag and the co-save record type differ.
		struct Weapon2HProxy
		{
			// ---- config (immutable) ----
			const char* tag;            // log tag, e.g. "greatsword"
			UInt32 proxyBaseFormId;     // base form id of the proxy weapon in kProxyPlugin
			UInt8 mainHandAnimType;     // animation type to stamp on the proxy for a MAIN-hand equip
			UInt32 recordType;          // co-save record type for this weapon's persisted original
			bool (*isMatch)(TESForm*);  // identifies an original weapon of this type

			// ---- cached ----
			UInt32 cachedProxyFormId = 0;

			// The proxy form is authored as a one-handed weapon so it can be placed in either hand. In
			// the off hand the engine renders it fine, but in the MAIN hand the 1H attach leaves the
			// mesh unbuilt (invisible). Switching the weapon's animation type to the 2H type for the
			// main-hand case makes the engine attach/animate it correctly. We capture the form's
			// natural (authored) type/enchant/damage once so we can restore them on unequip.
			UInt8 naturalType = 0;
			bool naturalTypeCaptured = false;

			EnchantmentItem* naturalEnchant = nullptr;
			TESEnchantableForm::CastingType16 naturalCasting = TESEnchantableForm::CastingType16::kConstantEffect;
			UInt16 naturalMaxCharge = 0;
			bool naturalEnchantCaptured = false;

			UInt16 naturalDamage = 0;
			bool naturalDamageCaptured = false;

			// The original weapon the active proxy stands in for (0 = none). Removed from inventory
			// while the proxy is held, given back when the proxy is stowed.
			UInt32 activeFormId = 0;

			// Recovered from the co-save on load so a save -> desktop -> reload doesn't lose the weapon.
			UInt32 persistedFormId = 0;

			// Deferred-stow flag: set when the proxy leaves the hand; a follow-up equip (a switch)
			// cancels it so we don't run a restore that would race the switch.
			bool pendingStow = false;

			// Count of proxy unequips WE trigger deliberately (e.g. to stop the proxy being dual-wielded
			// across both hands). The proxy-unequip handler consumes these so a deliberate internal
			// unequip is not mistaken for the player stowing the weapon.
			int internalProxyUnequipExpected = 0;

			// When set, the next real-weapon equip we observe is one WE triggered to rebuild the 2H
			// anim rig in the main hand (dual-wield resolution). The equip handler forces main-hand
			// intent for it instead of resolving the spellwheel/HIGGS intent.
			bool forceMainHandNextEquip = false;

			// Swap Drop & Hold Redux grab-equip: the convert pipeline is driven directly from the
			// provider callback (the equip event has already fired by then). Any follow-up equip
			// event for the same original within this window is engine churn from that convert and
			// must not start a second conversion.
			UInt32 swapDropConvertFormId = 0;
			std::chrono::steady_clock::time_point swapDropConvertTime{};

			Weapon2HProxy(const char* tag_, UInt32 proxyBase_, UInt8 mainAnim_, UInt32 record_, bool (*match_)(TESForm*))
				: tag(tag_), proxyBaseFormId(proxyBase_), mainHandAnimType(mainAnim_), recordType(record_), isMatch(match_)
			{
			}

			UInt32 GetProxyFormId()
			{
				if (cachedProxyFormId != 0)
				{
					return cachedProxyFormId;
				}
				cachedProxyFormId = GetFullFormIdFromEspAndFormId(kProxyPlugin, GetBaseFormID(proxyBaseFormId));
				return cachedProxyFormId;
			}

			void CaptureNaturalType(TESObjectWEAP* proxy)
			{
				if (!naturalTypeCaptured && proxy)
				{
					naturalType = proxy->gameData.type;
					naturalTypeCaptured = true;
				}
			}

			// Restore the proxy's authored animation type (called when it leaves the hand, or before an
			// off-hand equip, so a prior main-hand 2H switch never leaks across).
			void RestoreType()
			{
				if (!naturalTypeCaptured)
				{
					return;
				}
				TESForm* proxyForm = LookupFormByID(GetProxyFormId());
				TESObjectWEAP* proxy = proxyForm ? DYNAMIC_CAST(proxyForm, TESForm, TESObjectWEAP) : nullptr;
				if (proxy && proxy->gameData.type != naturalType)
				{
					proxy->gameData.type = naturalType;
					LOG_INFO("Weapon Unlocked VR: [%s] restored proxy animation type to natural (%u)", tag, naturalType);
				}
			}

			void CaptureNaturalEnchant(TESObjectWEAP* proxy)
			{
				if (!naturalEnchantCaptured && proxy)
				{
					naturalEnchant = proxy->enchantable.enchantment;
					naturalCasting = proxy->enchantable.castingType;
					naturalMaxCharge = proxy->enchantable.maxCharge;
					naturalEnchantCaptured = true;
				}
			}

			// Physically stamp an enchantment onto the proxy base form (not added to the player as a
			// spell, the way shields do it). Captures the proxy's authored state first so it can be undone.
			void ApplyEnchant(TESObjectWEAP* proxy, EnchantmentItem* enchant, UInt16 maxCharge,
				TESEnchantableForm::CastingType16 casting)
			{
				if (!proxy)
				{
					return;
				}
				CaptureNaturalEnchant(proxy);
				proxy->enchantable.enchantment = enchant;
				if (enchant)
				{
					proxy->enchantable.castingType = casting;
					proxy->enchantable.maxCharge = maxCharge;
				}
			}

			// Undo ApplyEnchant - put the proxy form back to its authored (un-enchanted) state when the
			// proxy leaves the hand, so the shared form never carries a stale enchantment.
			void RestoreEnchant()
			{
				if (!naturalEnchantCaptured)
				{
					return;
				}
				TESForm* proxyForm = LookupFormByID(GetProxyFormId());
				TESObjectWEAP* proxy = proxyForm ? DYNAMIC_CAST(proxyForm, TESForm, TESObjectWEAP) : nullptr;
				if (proxy && proxy->enchantable.enchantment != naturalEnchant)
				{
					proxy->enchantable.enchantment = naturalEnchant;
					proxy->enchantable.castingType = naturalCasting;
					proxy->enchantable.maxCharge = naturalMaxCharge;
					LOG_INFO("Weapon Unlocked VR: [%s] restored proxy enchantment to natural (none)", tag);
				}
			}

			void CaptureNaturalDamage(TESObjectWEAP* proxy)
			{
				if (!naturalDamageCaptured && proxy)
				{
					naturalDamage = proxy->damage.attackDamage;
					naturalDamageCaptured = true;
				}
			}

			// Copy the original weapon's base damage record straight onto the proxy weapon (both are
			// weapons). Captures the proxy's authored damage first so it can be restored on unequip.
			void ApplyDamage(TESObjectWEAP* proxy, TESForm* origForm)
			{
				TESObjectWEAP* orig = origForm ? DYNAMIC_CAST(origForm, TESForm, TESObjectWEAP) : nullptr;
				if (!proxy || !orig)
				{
					return;
				}
				CaptureNaturalDamage(proxy);
				proxy->damage.attackDamage = orig->damage.attackDamage;
				LOG_INFO("Weapon Unlocked VR: [%s] copied original damage record (%u) onto proxy", tag, orig->damage.attackDamage);
			}

			// Undo ApplyDamage - restore the proxy's authored base damage when it leaves the hand so the
			// shared form never carries a stale damage value.
			void RestoreDamage()
			{
				if (!naturalDamageCaptured)
				{
					return;
				}
				TESForm* proxyForm = LookupFormByID(GetProxyFormId());
				TESObjectWEAP* proxy = proxyForm ? DYNAMIC_CAST(proxyForm, TESForm, TESObjectWEAP) : nullptr;
				if (proxy && proxy->damage.attackDamage != naturalDamage)
				{
					proxy->damage.attackDamage = naturalDamage;
					LOG_INFO("Weapon Unlocked VR: [%s] restored proxy damage to natural (%u)", tag, naturalDamage);
				}
			}

			// Point the proxy at the original weapon's model so it renders identically in both first and
			// third person, and adopt its name. Set on the weapon's own texSwap (the MODL used for the
			// held model in both views) and, if present, the linked model - mirroring the shield path.
			void ApplyModel(TESObjectWEAP* proxy, const std::string& modelPath, const std::string& name)
			{
				if (!proxy)
				{
					return;
				}

				if (diagSkip2HModelSwap)
				{
					LOG_INFO("Weapon Unlocked VR: [diag] Skip2HModelSwap=1 - proxy keeps native mesh (no original weapon NIF applied)");
				}
				else if (!modelPath.empty())
				{
					proxy->texSwap.SetModelName(modelPath.c_str());
					if (proxy->model)
					{
						proxy->model->texSwap.SetModelName(modelPath.c_str());
					}
				}

				if (!name.empty())
				{
					proxy->fullName.name = BSFixedString(name.c_str());
				}
			}
		};

		// The two 2H weapon pipelines. Greatswords -> proxy 0x015C70 (2H sword anim); warhammers ->
		// proxy 0x015C72 (2H axe anim). Adding battleaxes later is just another instance here.
		Weapon2HProxy s_greatsword("greatsword", 0x015C70, TESObjectWEAP::GameData::kType_TwoHandSword, 'GSWD', IsGreatsword);
		Weapon2HProxy s_warhammer("warhammer", 0x015C72, TESObjectWEAP::GameData::kType_TwoHandAxe, 'WARH', IsWarhammer);
		Weapon2HProxy s_battleaxe("battleaxe", 0x015C74, TESObjectWEAP::GameData::kType_TwoHandAxe, 'BTLA', IsBattleaxe);
		Weapon2HProxy* const s_contexts[] = { &s_greatsword, &s_warhammer, &s_battleaxe };

		// Edge-detect state for "a 2H proxy is in the MAIN hand and a spell is in the OFF hand" so the
		// combination is logged once per transition (false->true), not every frame.
		bool s_mainProxyOffSpellCombo = false;

		// Returns the context whose proxy form matches formId, or nullptr.
		Weapon2HProxy* ContextForProxyForm(UInt32 formId)
		{
			for (Weapon2HProxy* w : s_contexts)
			{
				if (formId == w->GetProxyFormId())
				{
					return w;
				}
			}
			return nullptr;
		}

		// Returns the context whose weapon-type matcher accepts this form, or nullptr.
		Weapon2HProxy* ContextForOriginal(TESForm* form)
		{
			for (Weapon2HProxy* w : s_contexts)
			{
				if (w->isMatch(form))
				{
					return w;
				}
			}
			return nullptr;
		}

		void ScheduleEquipProxy(Weapon2HProxy& w, UInt32 actorFormId, UInt32 origFormId, bool intendedMainHand, const std::string& modelPath, const std::string& name, int frames);
		void ScheduleConvertInventory(Weapon2HProxy& w, UInt32 actorFormId, UInt32 restoreFormId, UInt32 removeFormId);

		// Deferred so the weapon equip finishes (its worn extra list is populated) before we pull it
		// back out. Both intents unequip the 2H weapon from the main hand.
		class UnequipWeaponTask : public TaskDelegate
		{
		public:
			Weapon2HProxy* m_w;
			UInt32 m_actorFormId;
			UInt32 m_formId;
			bool m_intendedMainHand;
			std::string m_modelPath;
			std::string m_name;
			int m_framesLeft;

			UnequipWeaponTask(Weapon2HProxy* w, UInt32 actorFormId, UInt32 formId, bool intendedMainHand, const std::string& modelPath, const std::string& name, int framesLeft)
				: m_w(w)
				, m_actorFormId(actorFormId)
				, m_formId(formId)
				, m_intendedMainHand(intendedMainHand)
				, m_modelPath(modelPath)
				, m_name(name)
				, m_framesLeft(framesLeft)
			{
			}

			virtual void Run() override
			{
				if (m_framesLeft > 0)
				{
					--m_framesLeft;
					if (g_task)
					{
						g_task->AddTask(new UnequipWeaponTask(m_w, m_actorFormId, m_formId, m_intendedMainHand, m_modelPath, m_name, m_framesLeft));
					}
					return;
				}

				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				TESForm* form = LookupFormByID(m_formId);
				if (!actor || !form)
				{
					LOG_INFO("Weapon Unlocked VR: [%s] unequip task aborted (actor/form missing)", m_w->tag);
					return;
				}

				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!equipMan)
				{
					LOG_INFO("Weapon Unlocked VR: [%s] unequip task aborted (no EquipManager)", m_w->tag);
					return;
				}

				// Find which worn list holds the weapon. A 2H weapon occupies the main-hand (right)
				// slot; we unequip from whichever worn list is present.
				BaseExtraList* rl = nullptr;
				BaseExtraList* ll = nullptr;
				ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
					actor->extraData.GetByType(kExtraData_ContainerChanges));
				if (containerChanges && containerChanges->data)
				{
					InventoryEntryData* entry = containerChanges->data->FindItemEntry(form);
					if (entry)
					{
						entry->GetExtraWornBaseLists(&rl, &ll);
					}
				}

				bool didUnequip = false;
				// preventEquip = true so the engine does not auto-equip a replacement when the weapon
				// leaves the hand.
				if (rl)
				{
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, form, rl, 1, GetRightHandSlot(), true, true, true, false, nullptr);
					didUnequip = true;
				}
				if (ll)
				{
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, form, ll, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
					didUnequip = true;
				}

				LOG_INFO("Weapon Unlocked VR: [%s] %s-hand intent -> unequipped \"%s\" (record %08X) from main hand (didUnequip=%d wornRight=%d wornLeft=%d)",
					m_w->tag, m_intendedMainHand ? "main" : "off",
					GetFormName(form), m_formId,
					didUnequip ? 1 : 0, rl ? 1 : 0, ll ? 1 : 0);

				// Original weapon is out of the main hand: equip the proxy to the hand that initiated the
				// equip. A couple of settle frames let the unequip finish first.
				if (didUnequip)
				{
					LOG_INFO("Weapon Unlocked VR: [%s] scheduling proxy equip to %s hand (model \"%s\")",
						m_w->tag, m_intendedMainHand ? "main" : "off", m_modelPath.empty() ? "<none>" : m_modelPath.c_str());
					ScheduleEquipProxy(*m_w, m_actorFormId, m_formId, m_intendedMainHand, m_modelPath, m_name, 2);
				}
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		// Forward declaration: defined after the task classes. Stows a context's proxy (removes the proxy
		// from inventory, gives the original weapon back). Called from the cross-type dual-wield guard so
		// the displaced weapon is cleaned up deterministically rather than via the racy event path.
		void HandleProxyWeaponUnequipped(Weapon2HProxy& w, Actor* actor);

		// Equips the proxy to whichever hand initiated the equip (main intent -> main hand, off intent
		// -> off hand), adding it to inventory first if needed. Deferred a couple of frames after the
		// original weapon's unequip so the slot is free.
		class EquipProxyWeaponTask : public TaskDelegate
		{
		public:
			Weapon2HProxy* m_w;
			UInt32 m_actorFormId;
			UInt32 m_origFormId;
			bool m_intendedMainHand;
			std::string m_modelPath;
			std::string m_name;
			int m_framesLeft;

			EquipProxyWeaponTask(Weapon2HProxy* w, UInt32 actorFormId, UInt32 origFormId, bool intendedMainHand, const std::string& modelPath, const std::string& name, int framesLeft)
				: m_w(w)
				, m_actorFormId(actorFormId)
				, m_origFormId(origFormId)
				, m_intendedMainHand(intendedMainHand)
				, m_modelPath(modelPath)
				, m_name(name)
				, m_framesLeft(framesLeft)
			{
			}

			virtual void Run() override
			{
				if (m_framesLeft > 0)
				{
					--m_framesLeft;
					if (g_task)
					{
						g_task->AddTask(new EquipProxyWeaponTask(m_w, m_actorFormId, m_origFormId, m_intendedMainHand, m_modelPath, m_name, m_framesLeft));
					}
					return;
				}

				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				const UInt32 proxyFormId = m_w->GetProxyFormId();
				TESForm* proxyForm = proxyFormId ? LookupFormByID(proxyFormId) : nullptr;
				if (!actor || !proxyForm)
				{
					LOG_INFO("Weapon Unlocked VR: [%s] proxy equip aborted (actor or proxy form %08X missing)", m_w->tag, proxyFormId);
					return;
				}

				TESObjectWEAP* proxyWeapon = DYNAMIC_CAST(proxyForm, TESForm, TESObjectWEAP);

				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!equipMan)
				{
					LOG_INFO("Weapon Unlocked VR: [%s] proxy equip aborted (no EquipManager)", m_w->tag);
					return;
				}

				// Dual-wield conflict: a proxy is still worn (left over in the OTHER hand from a previous
				// equip). The newest hand wins, so the guard below unequips the leftover proxy. We capture
				// the conflict now (before the guard clears it) because the resolution differs by winner.
				const bool dualWieldConflict = IsItemWorn(actor, proxyForm);

				// Make sure the proxy is in the player's inventory before equipping.
				SInt32 currentCount = 0;
				ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
					actor->extraData.GetByType(kExtraData_ContainerChanges));
				if (containerChanges && containerChanges->data)
				{
					InventoryEntryData* entry = containerChanges->data->FindItemEntry(proxyForm);
					if (entry)
					{
						currentCount = entry->countDelta;
					}
				}
				if (currentCount <= 0)
				{
					TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);
					VMClassRegistry* registry = (*g_skyrimVM) ? (*g_skyrimVM)->GetClassRegistry() : nullptr;
					if (registry && actorRef)
					{
						AddItem_Native(registry, 0, actorRef, proxyForm, 1, true);
						LOG_INFO("Weapon Unlocked VR: [%s] added proxy %08X to inventory", m_w->tag, proxyFormId);
					}
				}
				EnsureInventoryEntryExtendData(actor, proxyForm);

				// Re-read the INI so the [Diagnostics] Skip2HModelSwap toggle is live per-equip.
				loadConfig();
				// Swap the proxy's first/third-person model (and name) to the original weapon's BEFORE
				// equipping, so the engine builds its 3D from the correct .nif.
				m_w->ApplyModel(proxyWeapon, m_modelPath, m_name);
				LOG_INFO("Weapon Unlocked VR: [%s] applied original model to proxy %08X: \"%s\"",
					m_w->tag, proxyFormId, m_modelPath.empty() ? "<none>" : m_modelPath.c_str());

				// Transfer the original weapon's enchantment physically onto the proxy base form (NOT
				// added to the player as a spell, the way shields work). The original is still in
				// inventory at this point (removal happens later in the convert step), so its base-record
				// and player-applied (ExtraEnchantment) enchantments are both resolvable here.
				if (proxyWeapon)
				{
					TESForm* origForm = m_origFormId ? LookupFormByID(m_origFormId) : nullptr;
					UInt16 enchMaxCharge = 0;
					TESEnchantableForm::CastingType16 enchCasting = TESEnchantableForm::CastingType16::kFireAndForget;
					EnchantmentItem* origEnchant = ResolveWeaponEnchantment(actor, origForm, &enchMaxCharge, &enchCasting);
					m_w->ApplyEnchant(proxyWeapon, origEnchant, enchMaxCharge, enchCasting);
					if (origEnchant)
					{
						LOG_INFO("Weapon Unlocked VR: [%s] transferred enchantment %08X (maxCharge=%u) to proxy %08X",
							m_w->tag, origEnchant->formID, enchMaxCharge, proxyFormId);
					}
					else
					{
						LOG_INFO("Weapon Unlocked VR: [%s] original %08X has no enchantment - proxy left un-enchanted", m_w->tag, m_origFormId);
					}

					// Copy the original weapon's base damage record onto the proxy weapon.
					m_w->ApplyDamage(proxyWeapon, origForm);
				}

				// Animation/attach type: main hand uses this weapon's 2H type so the engine renders it
				// (a 1H attach left it invisible); off hand keeps the natural (1H) type. Set BEFORE the
				// equip so the engine builds the weapon with the right attach.
				if (proxyWeapon)
				{
					m_w->CaptureNaturalType(proxyWeapon);
					if (m_intendedMainHand)
					{
						proxyWeapon->gameData.type = m_w->mainHandAnimType;
						LOG_INFO("Weapon Unlocked VR: [%s] set proxy animation type to 2H (%u) for main hand", m_w->tag, m_w->mainHandAnimType);
					}
					else
					{
						proxyWeapon->gameData.type = m_w->naturalType;
						LOG_INFO("Weapon Unlocked VR: [%s] set proxy animation type to natural (%u) for off hand", m_w->tag, m_w->naturalType);
					}
				}

				// No dual-wielding proxies of this type: if a proxy is already worn (typically in the
				// OTHER hand - e.g. an off-hand proxy is up and a main-hand weapon is now being equipped),
				// unequip every worn proxy instance first so we end up with a single proxy in the target
				// hand. These are deliberate internal unequips, flagged so the unequip handler doesn't
				// mistake them for the player stowing the weapon.
				{
					BaseExtraList* prl = nullptr;
					BaseExtraList* pll = nullptr;
					ExtraContainerChanges* cc = static_cast<ExtraContainerChanges*>(
						actor->extraData.GetByType(kExtraData_ContainerChanges));
					if (cc && cc->data)
					{
						InventoryEntryData* pe = cc->data->FindItemEntry(proxyForm);
						if (pe)
						{
							pe->GetExtraWornBaseLists(&prl, &pll);
						}
					}
					if (prl)
					{
						++m_w->internalProxyUnequipExpected;
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, prl, 1, GetRightHandSlot(), true, true, true, false, nullptr);
						LOG_INFO("Weapon Unlocked VR: [%s] dual-wield guard: unequipped existing proxy from right hand", m_w->tag);
					}
					if (pll)
					{
						++m_w->internalProxyUnequipExpected;
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, pll, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
						LOG_INFO("Weapon Unlocked VR: [%s] dual-wield guard: unequipped existing proxy from left hand", m_w->tag);
					}
				}

				// No CROSS-type 2H dual-wielding either: e.g. don't allow a greatsword proxy in one hand
				// and a warhammer proxy in the other. For every OTHER weapon context with a worn proxy,
				// unequip it and deterministically stow it (remove its proxy, give its original back).
				// We flag the unequip as internal so the event handler doesn't ALSO schedule a (racy)
				// deferred stow - relying on that path left the displaced proxy stuck in inventory. The
				// newest 2H weapon wins.
				for (Weapon2HProxy* other : s_contexts)
				{
					if (other == m_w)
					{
						continue;
					}
					TESForm* otherProxy = LookupFormByID(other->GetProxyFormId());
					if (!otherProxy || !IsItemWorn(actor, otherProxy))
					{
						continue;
					}

					BaseExtraList* orl = nullptr;
					BaseExtraList* oll = nullptr;
					ExtraContainerChanges* occ = static_cast<ExtraContainerChanges*>(
						actor->extraData.GetByType(kExtraData_ContainerChanges));
					if (occ && occ->data)
					{
						InventoryEntryData* oe = occ->data->FindItemEntry(otherProxy);
						if (oe)
						{
							oe->GetExtraWornBaseLists(&orl, &oll);
						}
					}
					if (orl)
					{
						++other->internalProxyUnequipExpected;
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, otherProxy, orl, 1, GetRightHandSlot(), true, true, true, false, nullptr);
					}
					if (oll)
					{
						++other->internalProxyUnequipExpected;
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, otherProxy, oll, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
					}
					if (orl || oll)
					{
						LOG_INFO("Weapon Unlocked VR: [%s] cross-type dual-wield guard: unequipped worn [%s] proxy - stowing it (remove proxy, restore original)",
							m_w->tag, other->tag);

						// Deterministically remove the displaced proxy and restore its original weapon.
						HandleProxyWeaponUnequipped(*other, actor);
					}
				}

				// Main hand wins a dual-wield conflict: the proxy's shared anim type was last driven by
				// the OFF-hand (1H) proxy, so directly equipping the proxy to the main hand won't rebuild
				// the 2H anim rig. Instead re-equip the ORIGINAL 2H weapon to the main hand (this forces
				// the engine to rebuild the 2H rig); the normal equip flow - forced to main hand - then
				// swaps it back to the proxy as 2H. The leftover off-hand proxy was unequipped above.
				// (The anim type is restored to 1H later when the proxy leaves the main hand.)
				if (dualWieldConflict && m_intendedMainHand)
				{
					TESForm* origForm = m_origFormId ? LookupFormByID(m_origFormId) : nullptr;
					TESObjectWEAP* origWeap = origForm ? DYNAMIC_CAST(origForm, TESForm, TESObjectWEAP) : nullptr;
					if (origWeap)
					{
						m_w->forceMainHandNextEquip = true;
						BGSEquipSlot* mainSlot = (leftHandedMode != 0) ? GetLeftHandSlot() : GetRightHandSlot();
						CALL_MEMBER_FN(equipMan, EquipItem)(actor, origForm, nullptr, 1, mainSlot, true, false, false, nullptr);
						LOG_INFO("Weapon Unlocked VR: [%s] dual-wield: main hand wins - re-equipped original %08X to rebuild 2H anim (flow will swap to proxy)", m_w->tag, m_origFormId);
						return;
					}
				}

				// Target the hand that initiated: main intent -> main hand, off intent -> off hand.
				const bool mainHandIsLeftGameHand = (leftHandedMode != 0);
				const bool targetIsLeftSlot = m_intendedMainHand ? mainHandIsLeftGameHand : !mainHandIsLeftGameHand;
				BGSEquipSlot* slot = targetIsLeftSlot ? GetLeftHandSlot() : GetRightHandSlot();

				ArmFreezeTrace("2h proxy equip");
				CALL_MEMBER_FN(equipMan, EquipItem)(actor, proxyForm, nullptr, 1, slot, true, false, false, nullptr);
				LOG_INFO("Weapon Unlocked VR: [%s] equipped proxy %08X to %s hand",
					m_w->tag, proxyFormId, m_intendedMainHand ? "main" : "off");
				RefreshPlayerInventoryView(actor);
				ExtendSwapDropGrabEquip2HDrawMaintenanceForProxyConvert();

				// The 2H proxy is now in the off hand. If a proxy shield is being kept in the main hand
				// (it was displaced by this 2H equip), tell the shield module it can now re-seat the
				// shield - the conversion's equips are done, so there's no race.
				if (!m_intendedMainHand)
				{
					NotifyOffHand2HProxyReady(m_modelPath.c_str());
				}

				// Inventory swap (deferred until the proxy is settled-worn): give back the previously
				// converted weapon if we're switching, then take the new original out of inventory while
				// the proxy stands in for it. Mirrors the shield convert flow.
				if (m_origFormId != 0)
				{
					const UInt32 restoreFormId = (m_w->activeFormId != 0 && m_w->activeFormId != m_origFormId)
						? m_w->activeFormId
						: 0;
					m_w->activeFormId = m_origFormId;
					LOG_INFO("Weapon Unlocked VR: [%s] scheduling inventory convert (remove=%08X restore=%08X)", m_w->tag, m_origFormId, restoreFormId);
					ScheduleConvertInventory(*m_w, m_actorFormId, restoreFormId, m_origFormId);
				}
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		void ScheduleEquipProxy(Weapon2HProxy& w, UInt32 actorFormId, UInt32 origFormId, bool intendedMainHand, const std::string& modelPath, const std::string& name, int frames)
		{
			if (!g_task)
			{
				return;
			}
			g_task->AddTask(new EquipProxyWeaponTask(&w, actorFormId, origFormId, intendedMainHand, modelPath, name, frames));
		}

		void ScheduleUnequipWeapon(Weapon2HProxy& w, UInt32 actorFormId, UInt32 formId, bool intendedMainHand, const std::string& modelPath, const std::string& name, int frames)
		{
			if (formId == 0 || !g_task)
			{
				return;
			}
			g_task->AddTask(new UnequipWeaponTask(&w, actorFormId, formId, intendedMainHand, modelPath, name, frames));
		}

		// Deferred inventory swap: waits until the proxy is worn, then a ~1 second frame-based settle
		// (re-queued one task per frame so the game never blocks/freezes), then gives the previously
		// converted weapon back (switch case) and removes the original. Doing the swap mid
		// equip-transition corrupts the worn extra list, hence the settle.
		class ConvertInventoryTask : public TaskDelegate
		{
		public:
			Weapon2HProxy* m_w;
			UInt32 m_actorFormId;
			UInt32 m_restoreFormId;
			UInt32 m_removeFormId;
			int m_maxWaitFrames;
			int m_settleFrames;
			// Pre-removal unequip state: the unequip is issued once, then we wait (re-queued per frame)
			// for the engine's deferred equip queue to process it and clear the worn flag before the
			// inventory removal is allowed to run.
			bool m_unequipIssued = false;
			int m_wornWaitFrames = kWornClearWaitFrames;
			UInt32 m_grabRefId = 0;
			int m_crosshairClearWaitFrames = 0;
			bool m_loggedCrosshairWait = false;

			ConvertInventoryTask(Weapon2HProxy* w, UInt32 actorFormId, UInt32 restoreFormId, UInt32 removeFormId, int maxWaitFrames, int settleFrames, UInt32 grabRefId = 0, int crosshairClearWaitFrames = 0)
				: m_w(w)
				, m_actorFormId(actorFormId)
				, m_restoreFormId(restoreFormId)
				, m_removeFormId(removeFormId)
				, m_maxWaitFrames(maxWaitFrames)
				, m_settleFrames(settleFrames)
				, m_grabRefId(grabRefId)
				, m_crosshairClearWaitFrames(crosshairClearWaitFrames)
			{
			}

			void Reschedule()
			{
				if (g_task)
				{
					ConvertInventoryTask* next = new ConvertInventoryTask(
						m_w, m_actorFormId, m_restoreFormId, m_removeFormId, m_maxWaitFrames, m_settleFrames, m_grabRefId, m_crosshairClearWaitFrames);
					next->m_unequipIssued = m_unequipIssued;
					next->m_wornWaitFrames = m_wornWaitFrames;
					next->m_loggedCrosshairWait = m_loggedCrosshairWait;
					g_task->AddTask(next);
				}
			}

			virtual void Run() override
			{
				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				if (!actor)
				{
					return;
				}

				// 1) Wait for the proxy to actually be worn (frame-budgeted failsafe).
				TESForm* proxyForm = LookupFormByID(m_w->GetProxyFormId());
				const bool proxyWorn = proxyForm && IsItemWorn(actor, proxyForm);
				if (!proxyWorn && m_maxWaitFrames > 0)
				{
					--m_maxWaitFrames;
					Reschedule();
					return;
				}

				// 2) ~1 second settle AFTER the proxy is worn before touching inventory, counted in
				//    frames (re-queue one task per frame). This NEVER blocks the game thread.
				if (m_settleFrames > 0)
				{
					if (m_settleFrames == kConvertSettleFrames)
					{
						LOG_INFO("Weapon Unlocked VR: [%s] convert: proxy worn, settling %d frames before removing original", m_w->tag, m_settleFrames);
					}
					--m_settleFrames;
					Reschedule();
					return;
				}

				TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);

				TESForm* removeForm = m_removeFormId ? LookupFormByID(m_removeFormId) : nullptr;
				if (m_grabRefId != 0 && m_crosshairClearWaitFrames > 0 &&
					IsCrosshairOnGrabbedItem(m_grabRefId, removeForm))
				{
					if (!m_loggedCrosshairWait)
					{
						m_loggedCrosshairWait = true;
						LOG_INFO("Weapon Unlocked VR: [%s] convert: crosshair still on grabbed item %08X - deferring soft-hide for moreHUD",
							m_w->tag, m_grabRefId);
					}
					--m_crosshairClearWaitFrames;
					Reschedule();
					return;
				}

				if (m_restoreFormId)
				{
					TESForm* restoreForm = LookupFormByID(m_restoreFormId);
					// Give the previous weapon back if it isn't already visible in inventory (may be
					// soft-hidden from its own proxy conversion).
					if (restoreForm && !IsItemInInventory(actor, restoreForm))
					{
						RestoreOriginalWeaponToInventory(actor, actorRef, restoreForm, m_w->tag, m_restoreFormId, "convert");
					}
				}

				if (removeForm)
				{
					// A 2H weapon is a same-slot swap, so the original can keep a STALE worn extra list
					// even after the proxy has taken over the hand. If it's still worn, cleanly unequip it
					// FIRST (engine-suppressed, preventEquip=true) - but UnequipItem is processed through
					// the engine's DEFERRED equip queue, so the worn flag does NOT clear on this frame.
					// We issue the unequip once, then re-queue until the worn flag clears (or we strip
					// stale extras as a last resort). After that we SOFT-HIDE the entry (countDelta=0)
					// instead of RemoveItem: PlayerCharacter::Update keeps stale pointers to the original
					// weapon's extendDataList for many frames after a same-slot swap, and RemoveItem frees
					// that memory (UAF CTD on main thread in BSExtraDataList::GetExtraDataWithoutLocking).
					if (IsItemWorn(actor, removeForm))
					{
						if (!m_unequipIssued)
						{
							m_unequipIssued = true;
							EquipManager* equipMan = EquipManager::GetSingleton();
							ExtraContainerChanges* cc = static_cast<ExtraContainerChanges*>(
								actor->extraData.GetByType(kExtraData_ContainerChanges));
							BaseExtraList* rl = nullptr;
							BaseExtraList* ll = nullptr;
							if (cc && cc->data)
							{
								InventoryEntryData* entry = cc->data->FindItemEntry(removeForm);
								if (entry)
								{
									entry->GetExtraWornBaseLists(&rl, &ll);
								}
							}
							if (equipMan && rl)
							{
								CALL_MEMBER_FN(equipMan, UnequipItem)(actor, removeForm, rl, 1, GetRightHandSlot(), true, true, true, false, nullptr);
							}
							if (equipMan && ll)
							{
								CALL_MEMBER_FN(equipMan, UnequipItem)(actor, removeForm, ll, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
							}
							LOG_INFO("Weapon Unlocked VR: [%s] convert: original %08X still worn (stale worn list) - unequipped, waiting for worn flag to clear before soft-hide",
								m_w->tag, m_removeFormId);
						}

						if (m_wornWaitFrames > 0)
						{
							--m_wornWaitFrames;
							Reschedule();
							return;
						}

						if (!IsMoreHudLoaded())
						{
							StripStaleWornExtras(actor, removeForm);
							LOG_INFO("Weapon Unlocked VR: [%s] convert: original %08X worn flag never cleared - stripped stale worn extras before soft-hide",
								m_w->tag, m_removeFormId);
						}
						else
						{
							LOG_INFO("Weapon Unlocked VR: [%s] convert: original %08X worn flag never cleared - skipping worn-extra strip for moreHUD",
								m_w->tag, m_removeFormId);
						}
					}

					const bool hidden = HideOriginalInventoryEntryWhileProxyActive(actor, removeForm);
					InventoryEntryData* hiddenEntry = FindInventoryEntry(actor, removeForm);
					if (IsMoreHudLoaded())
					{
						LOG_INFO("Weapon Unlocked VR: [%s] convert: moreHUD suppress on weapon %08X (countDelta=%d, worn=%d, didSuppress=%d)",
							m_w->tag, m_removeFormId, hiddenEntry ? hiddenEntry->countDelta : -1,
							IsItemWorn(actor, removeForm) ? 1 : 0, hidden ? 1 : 0);
					}
					else
					{
						LOG_INFO("Weapon Unlocked VR: [%s] convert: soft-hiding weapon %08X (countDelta=0, worn=%d, didHide=%d)",
							m_w->tag, m_removeFormId, IsItemWorn(actor, removeForm) ? 1 : 0, hidden ? 1 : 0);
					}
				}

				LOG_INFO("Weapon Unlocked VR: [%s] convert: complete", m_w->tag);
				RefreshPlayerInventoryView(actor);
				FinishSwapDropGrabEquip2HDrawMaintenance();
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		void ScheduleConvertInventory(Weapon2HProxy& w, UInt32 actorFormId, UInt32 restoreFormId, UInt32 removeFormId)
		{
			if (!g_task)
			{
				return;
			}
			const UInt32 grabRefId = s_swapDropPendingGrabRefId;
			const int crosshairWait = grabRefId != 0 ? kCrosshairClearMaxWaitFrames : 0;
			s_swapDropPendingGrabRefId = 0;
			g_task->AddTask(new ConvertInventoryTask(&w, actorFormId, restoreFormId, removeFormId, 90, kConvertSettleFrames, grabRefId, crosshairWait));
		}

		// When the proxy leaves the hand for good (a genuine stow), take it back out of the inventory
		// and hand the original weapon back, reversing the equip-time conversion.
		class RestoreWeaponTask : public TaskDelegate
		{
		public:
			Weapon2HProxy* m_w;
			UInt32 m_actorFormId;
			UInt32 m_proxyFormId;
			UInt32 m_weaponFormId;
			int m_framesLeft;

			RestoreWeaponTask(Weapon2HProxy* w, UInt32 actorFormId, UInt32 proxyFormId, UInt32 weaponFormId, int framesLeft)
				: m_w(w)
				, m_actorFormId(actorFormId)
				, m_proxyFormId(proxyFormId)
				, m_weaponFormId(weaponFormId)
				, m_framesLeft(framesLeft)
			{
			}

			void Reschedule()
			{
				if (g_task)
				{
					g_task->AddTask(new RestoreWeaponTask(m_w, m_actorFormId, m_proxyFormId, m_weaponFormId, m_framesLeft));
				}
			}

			virtual void Run() override
			{
				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				if (!actor)
				{
					return;
				}

				TESForm* proxyForm = LookupFormByID(m_proxyFormId);

				// Brief settle so we don't act on the same frame the unequip transition finishes (can
				// hang the game). We used to also wait for the proxy to be UNWORN, but when an off-hand
				// 2H displaces a main-hand 2H, Skyrim AUTO-RE-EQUIPS the displaced proxy to the now-empty
				// main hand - so it stays worn forever and the removal below was skipped, leaving both
				// the proxy and the original in inventory. Now we settle a fixed few frames, then force
				// the proxy out (unequip if needed) and remove it unconditionally.
				if (m_framesLeft > 0)
				{
					--m_framesLeft;
					Reschedule();
					return;
				}

				TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);
				TESForm* weaponForm = LookupFormByID(m_weaponFormId);

				if (proxyForm)
				{
					// If auto-re-equip put the proxy back on a hand, unequip it and remove it from
					// inventory IN THE SAME FRAME (the long-proven behavior). Do NOT wait for the worn
					// flag to clear here: the engine auto-re-equips the proxy again during any wait
					// (the hand is otherwise empty), so the flag never clears - and force-stripping the
					// worn extras off a GENUINELY equipped item and then removing it corrupts the
					// engine's live equip state, which hard-freezes the game on the next equip. The
					// same-frame removal lands before the auto-equip can re-process, closing that
					// window entirely.
					if (IsItemWorn(actor, proxyForm))
					{
						EquipManager* equipMan = EquipManager::GetSingleton();
						ExtraContainerChanges* cc = static_cast<ExtraContainerChanges*>(
							actor->extraData.GetByType(kExtraData_ContainerChanges));
						BaseExtraList* prl = nullptr;
						BaseExtraList* pll = nullptr;
						if (cc && cc->data)
						{
							InventoryEntryData* pe = cc->data->FindItemEntry(proxyForm);
							if (pe)
							{
								pe->GetExtraWornBaseLists(&prl, &pll);
							}
						}
						if (equipMan && prl)
						{
							++m_w->internalProxyUnequipExpected;
							CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, prl, 1, GetRightHandSlot(), true, true, true, false, nullptr);
						}
						if (equipMan && pll)
						{
							++m_w->internalProxyUnequipExpected;
							CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, pll, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
						}
						LOG_INFO("Weapon Unlocked VR: [%s] restore: proxy %08X was re-worn (auto-equip) - unequipped before removal", m_w->tag, m_proxyFormId);
					}

					LOG_INFO("Weapon Unlocked VR: [%s] restore: removing proxy %08X from inventory", m_w->tag, m_proxyFormId);
					RemoveItemFromInventory(actorRef, proxyForm, 1, true);
				}

				// Give the original back (un-hide if we soft-hidden it during convert, else add fresh).
				int shoulderZone = 0;
				if (ShouldFinalizeAsShoulderHolster(m_weaponFormId, &shoulderZone))
				{
					RestoreOriginalWeaponToInventory(actor, actorRef, weaponForm, m_w->tag, m_weaponFormId, "restore (shoulder holster)");
					FinalizeShoulderHolsterRestore(actor, m_weaponFormId, shoulderZone);
				}
				else
				{
					RestoreOriginalWeaponToInventory(actor, actorRef, weaponForm, m_w->tag, m_weaponFormId, "restore");
				}
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		void HandleProxyWeaponUnequipped(Weapon2HProxy& w, Actor* actor)
		{
			if (!actor || w.activeFormId == 0 || !g_task)
			{
				return;
			}

			const UInt32 weaponFormId = w.activeFormId;
			w.activeFormId = 0;

			LOG_INFO("Weapon Unlocked VR: [%s] proxy stowed -> scheduling restore of weapon %08X, remove proxy", w.tag, weaponFormId);
			g_task->AddTask(new RestoreWeaponTask(&w, actor->formID, w.GetProxyFormId(), weaponFormId, 30));
		}

		// Deferred proxy stow check. If a follow-up equip (a switch) clears the pending flag before this
		// fires, we do nothing - the switch's convert handles the previous weapon.
		// Deferred enchant restore. We must NOT null the shared proxy form's enchantment the instant it
		// is unequipped: the engine removes the worn weapon's enchant glow (VFX) during the unequip and
		// reads the form's enchantment to do so. Clearing it immediately orphans that glow, which then
		// lingers on the next (different) weapon the proxy stands in for. So we wait a few frames - long
		// enough for the engine's unequip teardown to run with the enchant still present - and only then
		// restore the form to its authored (un-enchanted) state. If a switch re-equipped the proxy in the
		// meantime (it is worn again), we skip the restore: that equip already stamped the correct
		// enchantment via ApplyEnchant, and nulling it here would wrongly strip a freshly-applied enchant.
		class DeferredEnchantRestoreTask : public TaskDelegate
		{
		public:
			Weapon2HProxy* m_w;
			UInt32 m_actorFormId;
			int m_framesLeft;

			DeferredEnchantRestoreTask(Weapon2HProxy* w, UInt32 actorFormId, int framesLeft)
				: m_w(w), m_actorFormId(actorFormId), m_framesLeft(framesLeft)
			{
			}

			virtual void Run() override
			{
				if (m_framesLeft > 0)
				{
					--m_framesLeft;
					if (g_task)
					{
						g_task->AddTask(new DeferredEnchantRestoreTask(m_w, m_actorFormId, m_framesLeft));
					}
					return;
				}

				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				TESForm* proxyForm = LookupFormByID(m_w->GetProxyFormId());
				if (!actor || !proxyForm)
				{
					return;
				}

				// Re-equipped by a switch - leave its (freshly applied) enchantment alone.
				if (IsItemWorn(actor, proxyForm))
				{
					return;
				}

				m_w->RestoreEnchant();
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		class ProxyStowTask : public TaskDelegate
		{
		public:
			Weapon2HProxy* m_w;
			UInt32 m_actorFormId;
			int m_framesLeft;

			ProxyStowTask(Weapon2HProxy* w, UInt32 actorFormId, int framesLeft)
				: m_w(w)
				, m_actorFormId(actorFormId)
				, m_framesLeft(framesLeft)
			{
			}

			virtual void Run() override
			{
				if (!m_w->pendingStow)
				{
					return;
				}

				if (m_framesLeft > 0)
				{
					--m_framesLeft;
					if (g_task)
					{
						g_task->AddTask(new ProxyStowTask(m_w, m_actorFormId, m_framesLeft));
					}
					return;
				}

				m_w->pendingStow = false;

				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				if (actor)
				{
					const UInt32 proxyFormId = m_w->GetProxyFormId();
					if (IsProxyThrowUnequipPending(proxyFormId))
					{
						LOG_INFO("Weapon Unlocked VR: [throw] [%s] deferred proxy stow confirmed (throw) -> delaying restore of weapon %08X", m_w->tag, m_w->activeFormId);
						ScheduleDelayedThrowProxyRestore(actor, proxyFormId);
						return;
					}

					LOG_INFO("Weapon Unlocked VR: [%s] deferred proxy stow confirmed (no switch followed) -> restore weapon %08X", m_w->tag, m_w->activeFormId);
					HandleProxyWeaponUnequipped(*m_w, actor);
				}
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		// Runs the full original -> proxy conversion for an original 2H weapon that just landed in a
		// hand with a known hand intent. Shared by the equip-event handler (spellwheel / holster /
		// menu intent) and the Swap Drop & Hold Redux grab-equip path (intent comes from the
		// provider's VR controller).
		void StartOriginal2HConvert(Weapon2HProxy& w, Actor* actor, UInt32 formId, bool intendedMainHand)
		{
			TESForm* item = LookupFormByID(formId);
			if (!actor || !item)
			{
				return;
			}

			// Capture the original weapon's model + name now, to transfer onto the proxy.
			TESObjectWEAP* origWeapon = DYNAMIC_CAST(item, TESForm, TESObjectWEAP);
			const std::string origModelPath = GetWeaponModelPath(origWeapon);
			const std::string origName = GetFormName(item);

			// This is a (new) weapon equip - if a proxy stow was pending it means we're switching
			// weapons, not stowing. Cancel it; the convert restores the previous one.
			if (w.pendingStow)
			{
				w.pendingStow = false;
				LOG_INFO("Weapon Unlocked VR: [%s] new weapon equip -> cancelling pending proxy stow (treat as switch)", w.tag);
			}

			// If a proxy shield is in the main hand, an OFF-hand 2H equip would let the engine knock
			// the shield out of the main hand (this original weapon is genuinely two-handed) and the
			// shield logic would then stow it. Tell the shield module to keep the shield and re-seat
			// it to the main hand once this 2H proxy settles in the off hand. A MAIN-hand 2H equip
			// is a swap (shield out, 2H in) - stow the proxy so it does not linger in inventory.
			if (intendedMainHand)
			{
				if (GetActiveShieldProxyOriginalFormId() != 0)
				{
					NotifyMainHand2HEquipStowShield(actor);
				}
			}
			else
			{
				NotifyOffHand2HEquipKeepShield();
			}

			// Both a main-hand and an off-hand equip intent unequip the weapon from the main hand.
			// Deferred a couple of frames so the equip settles first.
			LOG_INFO("Weapon Unlocked VR: [%s] %s-hand intent -> scheduling unequip of \"%s\" (record %08X) from main hand",
				w.tag, intendedMainHand ? "main" : "off", GetFormName(item), formId);

			ScheduleUnequipWeapon(w, actor->formID, formId, intendedMainHand, origModelPath, origName, 2);
		}

		// Cross-body hand swap (Swap Drop & Hold Redux kSwapPullComplete): the proxy is already worn and
		// the original is soft-hidden in inventory, so we cannot run the grab path (equip original ->
		// unequip original -> equip proxy). Re-seat the existing proxy directly in the destination hand.
		void StartOriginal2HHandSwap(Weapon2HProxy& w, Actor* actor, UInt32 formId, bool intendedMainHand)
		{
			TESForm* item = LookupFormByID(formId);
			if (!actor || !item)
			{
				return;
			}

			TESObjectWEAP* origWeapon = DYNAMIC_CAST(item, TESForm, TESObjectWEAP);
			const std::string origModelPath = GetWeaponModelPath(origWeapon);
			const std::string origName = GetFormName(item);

			w.pendingStow = false;

			if (intendedMainHand)
			{
				if (GetActiveShieldProxyOriginalFormId() != 0)
				{
					NotifyMainHand2HEquipStowShield(actor);
				}
			}
			else
			{
				NotifyOffHand2HEquipKeepShield();
			}

			LOG_INFO("Weapon Unlocked VR: [%s] cross-body swap -> scheduling proxy equip to %s hand (original %08X)",
				w.tag, intendedMainHand ? "main" : "off", formId);

			ScheduleEquipProxy(w, actor->formID, formId, intendedMainHand, origModelPath, origName, 2);
		}

		// Single equip listener for every 2H weapon pipeline. On equip it figures out which weapon type
		// (if any) was equipped and runs that context's proxy flow; on unequip it detects a stow of any
		// context's proxy. Both share the exact same logic, parameterized by the matched context.
		class WeaponEquipEventHandler : public BSTEventSink<TESEquipEvent>
		{
		public:
			static WeaponEquipEventHandler* GetSingleton()
			{
				static WeaponEquipEventHandler instance;
				return &instance;
			}

			virtual EventResult ReceiveEvent(TESEquipEvent* evn, EventDispatcher<TESEquipEvent>* /*dispatcher*/) override
			{
				PlayerCharacter* player = *g_thePlayer;
				if (!evn || !player || !evn->actor)
				{
					return kEvent_Continue;
				}

				// Only the player, not NPCs.
				Actor* actor = DYNAMIC_CAST(evn->actor, TESObjectREFR, Actor);
				if (!actor || actor != player)
				{
					return kEvent_Continue;
				}

				// When one of our proxies leaves the hand, restore its authored animation type / enchant
				// / damage, then defer the inventory stow: if a switch follows within a few frames it
				// cancels this, otherwise we give the original back and remove the proxy.
				if (!evn->equipped)
				{
					Weapon2HProxy* w = ContextForProxyForm(evn->baseObject);
					if (!w)
					{
						return kEvent_Continue;
					}

					if (IsProxyThrowReEquipRedirectActive(evn->baseObject))
					{
						if (w->internalProxyUnequipExpected > 0)
						{
							--w->internalProxyUnequipExpected;
						}
						LOG_INFO("Weapon Unlocked VR: [throw] [%s] catch redirect proxy unequip consumed (not stowing)", w->tag);
						return kEvent_Continue;
					}

					const bool throwCatchDelayActive = IsProxyThrowUnequipPending(evn->baseObject);
					if (!throwCatchDelayActive)
					{
						w->RestoreType();
						// Enchant restore is deferred (see DeferredEnchantRestoreTask): nulling it now would
						// orphan the engine's enchant glow and make the VFX linger on the next weapon.
						if (g_task)
						{
							g_task->AddTask(new DeferredEnchantRestoreTask(w, actor->formID, 5));
						}
						w->RestoreDamage();
					}

					// A proxy unequip we triggered ourselves (anti-dual-wield) - not a player stow.
					if (w->internalProxyUnequipExpected > 0)
					{
						--w->internalProxyUnequipExpected;
						LOG_INFO("Weapon Unlocked VR: [%s] internal proxy unequip consumed (dual-wield guard), not stowing", w->tag);
						return kEvent_Continue;
					}

					if (IsShoulderHolsterPendingForProxy(evn->baseObject))
					{
						w->pendingStow = false;
						LOG_INFO("Weapon Unlocked VR: [shoulder] [%s] proxy unequip -> immediate holster restore for weapon %08X", w->tag, w->activeFormId);
						HandleProxyWeaponUnequipped(*w, actor);
						return kEvent_Continue;
					}

					if (w->activeFormId != 0 && !w->pendingStow)
					{
						w->pendingStow = true;
						LOG_INFO("Weapon Unlocked VR: [%s] proxy unequip - deferring stow (cancels if a switch follows) weapon=%08X", w->tag, w->activeFormId);
						if (g_task)
						{
							g_task->AddTask(new ProxyStowTask(w, actor->formID, 5));
						}
					}
					return kEvent_Continue;
				}

				// equipped == true below.

				// Never react to our own proxies - that would loop (equip -> unequip -> equip).
				if (Weapon2HProxy* proxyCtx = ContextForProxyForm(evn->baseObject))
				{
					if (evn->equipped)
					{
						if (TryHandleThrowCatchReEquip(actor, evn->baseObject))
						{
							return kEvent_Continue;
						}
					}
					return kEvent_Continue;
				}

				TESForm* item = LookupFormByID(evn->baseObject);
				Weapon2HProxy* w = ContextForOriginal(item);
				if (!w)
				{
					return kEvent_Continue;
				}

				ArmThrowCatchEquipIntentIfActive(evn->baseObject);

				bool intendedMainHand = false;
				bool fromMenu = false;

				// If this equip is the original weapon WE re-equipped to rebuild the main-hand 2H anim
				// rig (dual-wield resolution), force main-hand intent rather than resolving the
				// spellwheel/HIGGS intent (which is meaningless for a programmatic equip).
				if (w->forceMainHandNextEquip)
				{
					w->forceMainHandNextEquip = false;
					intendedMainHand = true;
					LOG_INFO("Weapon Unlocked VR: [%s] forced main-hand intent for rebuild re-equip of \"%s\" (record %08X)",
						w->tag, GetFormName(item), evn->baseObject);
				}
				else
				{
					// Same wiring the shield logic uses: spellwheel orb -> HIGGS grab -> menu controller,
					// resolved to main/off hand with left-handed mode already accounted for.
					const bool haveIntent = ResolveEquipHandIntentForForm(evn->baseObject, intendedMainHand, fromMenu);
					if (!haveIntent)
					{
						LOG_INFO("Weapon Unlocked VR: [%s] equipped \"%s\" (record %08X) - hand intent UNKNOWN, no action",
							w->tag, GetFormName(item), evn->baseObject);
						return kEvent_Continue;
					}
				}

				LOG_INFO("Weapon Unlocked VR: [%s] equipped \"%s\" (record %08X) initiated from %s hand%s",
					w->tag, GetFormName(item), evn->baseObject,
					intendedMainHand ? "main" : "off",
					fromMenu ? " (from menu)" : "");

				StartOriginal2HConvert(*w, actor, evn->baseObject, intendedMainHand);

				return kEvent_Continue;
			}
		};

		// Removes a stray proxy left in inventory after a hard load, giving the persisted original
		// weapon back first so it is never lost across save -> desktop -> reload.
		class CleanupStrayProxyTask : public TaskDelegate
		{
		public:
			Weapon2HProxy* m_w;
			UInt32 m_actorFormId;
			UInt32 m_proxyFormId;
			int m_settleFramesLeft;

			CleanupStrayProxyTask(Weapon2HProxy* w, UInt32 actorFormId, UInt32 proxyFormId, int settleFramesLeft)
				: m_w(w)
				, m_actorFormId(actorFormId)
				, m_proxyFormId(proxyFormId)
				, m_settleFramesLeft(settleFramesLeft)
			{
			}

			virtual void Run() override
			{
				if (m_settleFramesLeft > 0)
				{
					--m_settleFramesLeft;
					if (g_task)
					{
						g_task->AddTask(new CleanupStrayProxyTask(m_w, m_actorFormId, m_proxyFormId, m_settleFramesLeft));
					}
					return;
				}

				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				TESForm* proxyForm = LookupFormByID(m_proxyFormId);
				if (!actor || !proxyForm)
				{
					return;
				}

				// If the proxy is the currently active stand-in, leave it alone.
				if (m_w->activeFormId != 0)
				{
					return;
				}

				if (!IsItemInInventory(actor, proxyForm))
				{
					return;
				}

				TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);

				// The proxy is a transient stand-in; the only reliable record of the real weapon across
				// a hard load is the form id we persisted to the co-save. Give it back BEFORE removing
				// the proxy.
				if (m_w->persistedFormId != 0)
				{
					TESForm* weaponForm = LookupFormByID(m_w->persistedFormId);
					if (weaponForm)
					{
						const char* gn = nullptr;
						TESFullName* fn = DYNAMIC_CAST(weaponForm, TESForm, TESFullName);
						if (fn)
						{
							gn = fn->GetName();
						}
						LOG_INFO("Weapon Unlocked VR: [%s][load] restoring persisted weapon \"%s\" (%08X) on load",
							m_w->tag, (gn && gn[0] != '\0') ? gn : "<unnamed>", m_w->persistedFormId);
						AddItemToInventory(actorRef, weaponForm, 1, true);
					}
					else
					{
						LOG_INFO("Weapon Unlocked VR: [%s][load] persisted weapon %08X could not be resolved - not restored", m_w->tag, m_w->persistedFormId);
					}
					m_w->persistedFormId = 0;
				}

				LOG_INFO("Weapon Unlocked VR: [%s][load] removing stray proxy %08X from inventory", m_w->tag, m_proxyFormId);
				RemoveItemFromInventory(actorRef, proxyForm, 1000, true);
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		// ---- Manual off-hand spellcasting -------------------------------------------------------------
		// The engine refuses to cast an off-hand spell while a two-handed-animation weapon occupies the
		// main hand. Our main-hand proxy uses a 2H animation type, so the engine blocks the off-hand
		// spell. We drive it ourselves: read the off-hand controller trigger and charge/fire/concentrate
		// the readied spell manually, paying magicka and playing the cast animation. (Ported from 2H
		// Weapons Unlocked.)

		typedef void(*_SetAnimationVariableBool)(VMClassRegistry* registry, UInt64 stackID, TESObjectREFR* refr, BSFixedString* variableName, bool value);
		RelocAddr<_SetAnimationVariableBool> sub_SetAnimationVariableBool(0x9D1AF0);

		// Game's HUD notification (same function Papyrus Debug.Notification uses). Queue-based, so it is
		// safe to call from our task thread. SkyrimVR 1.4.15 offset from CommonLibVR's RE::Offset table.
		typedef void(*_DebugNotification)(const char* msg, const char* soundToPlay, bool cancelIfAlreadyQueued);
		RelocAddr<_DebugNotification> sub_DebugNotification(0x908170);

		constexpr UInt32 kMagickaActorValue = 25;

		// Per-frame haptic pulse length (microseconds) for the off-hand controller while a spell is being
		// charged/held. Re-issued every frame so it feels continuous; max single OpenVR pulse is ~3999us.
		constexpr unsigned short kManualCastHapticMicroSec = 2000;

		bool s_offhandTriggerWasDown = false;
		bool s_offhandGripWasDown = false;
		bool s_manualOffhandConcentrationCasting = false;
		bool s_manualOffhandFireForgetPrimed = false;
		bool s_manualOffhandIsLeftGameHand = true;
		std::chrono::steady_clock::time_point s_lastManualOffhandMagickaDrainTime{};

		// Manual main-hand casting while a real off-hand shield is equipped (armed from the first block).
		bool s_offShieldMainTriggerWasDown = false;
		bool s_offShieldMainGripWasDown = false;
		bool s_manualOffShieldMainConcentrationCasting = false;
		bool s_manualOffShieldMainFireForgetPrimed = false;
		bool s_manualOffShieldMainIsLeftGameHand = true;
		std::chrono::steady_clock::time_point s_lastManualOffShieldMainMagickaDrainTime{};

		// ---- Manual cast charge SFX (SNDR / BGSSoundDescriptorForm) ---------------------------------
		// The off-hand spell is cast manually (the engine won't, while a 2H-anim proxy is in the main
		// hand), which means the engine's own charge/cast-loop sound never plays. We drive it ourselves
		// using the game's BSAudioManager: build a sound from a sound descriptor and play it following
		// the casting hand, then stop it when the charge ends. SkyrimVR 1.4.15.1 raw offsets are taken
		// from CommonLibVR's RE::Offset tables (image-base relative, same convention as RelocAddr here).
		struct VRSoundHandle
		{
			UInt32 soundID = 0xFFFFFFFF;  // 00
			bool   assumeSuccess = false; // 04
			UInt8  pad05 = 0;             // 05
			UInt16 pad06 = 0;             // 06
			UInt32 state = 0;             // 08
		};

		typedef VRSoundHandle* (*_GetAudioManagerSingleton)();
		RelocAddr<_GetAudioManagerSingleton> sub_BSAudioManager_GetSingleton(0xC29430);

		typedef bool (*_BuildSoundDataFromDescriptor)(void* manager, VRSoundHandle* handle, void* soundDescriptor, UInt32 flags);
		RelocAddr<_BuildSoundDataFromDescriptor> sub_BSAudioManager_BuildSoundDataFromDescriptor(0xC29F60);

		typedef bool (*_SoundHandlePlay)(VRSoundHandle* handle);
		RelocAddr<_SoundHandlePlay> sub_BSSoundHandle_Play(0xC283E0);

		typedef bool (*_SoundHandleStop)(VRSoundHandle* handle);
		RelocAddr<_SoundHandleStop> sub_BSSoundHandle_Stop(0xC284B0);

		typedef void (*_SoundHandleSetObjectToFollow)(VRSoundHandle* handle, NiAVObject* node);
		RelocAddr<_SoundHandleSetObjectToFollow> sub_BSSoundHandle_SetObjectToFollow(0xC289C0);

		// SNDR (sound descriptor) records, picked by the spell's element / school. Fire-and-forget and
		// concentration both use the same charge-loop SFX while the trigger is held.
		constexpr UInt32 kChargeSndrIce         = 0x0003EDD5;
		constexpr UInt32 kChargeSndrHealing     = 0x00056622;
		constexpr UInt32 kChargeSndrShock       = 0x0003F20C;
		constexpr UInt32 kChargeSndrFire        = 0x0003C8F9;
		constexpr UInt32 kChargeSndrIllusion    = 0x0006F6D3;
		constexpr UInt32 kChargeSndrConjuration = 0x00056B75;

		// SNDR records for the spell RELEASE (fire-and-forget cast on trigger release). Only these three
		// elements have a release SFX; any other spell type releases silently.
		constexpr UInt32 kReleaseSndrFire     = 0x0003F2EA;
		constexpr UInt32 kReleaseSndrFrost    = 0x0003EAC6;
		constexpr UInt32 kReleaseSndrIllusion = 0x000AC037;

		// SNDR records for the concentration cast LOOP - played continuously for as long as the off-hand
		// trigger is held and a concentration spell is actually being fired. Only these elements have a
		// loop; any other concentration spell casts silently.
		constexpr UInt32 kConcentrationSndrFire    = 0x0003E5E4;
		constexpr UInt32 kConcentrationSndrFrost   = 0x0003E5CB;
		constexpr UInt32 kConcentrationSndrShock   = 0x0003F205;
		constexpr UInt32 kConcentrationSndrHealing = 0x00057C61;

		VRSoundHandle s_manualCastChargeSound{};
		bool s_manualCastChargeSoundActive = false;

		VRSoundHandle s_manualCastConcentrationSound{};
		bool s_manualCastConcentrationSoundActive = false;

		// Maps a spell to a charge SFX. Damage type (fire/frost/shock) is read from each magic effect's
		// resistance actor value; failing that, the magic school chooses healing/illusion/conjuration.
		// Anything we can't classify (e.g. alteration, or a spell with no effects) gets a random SFX.
		UInt32 PickManualCastChargeSndr(SpellItem* spell)
		{
			int school = -1;
			if (spell)
			{
				MagicItem* magicItem = spell;
				const UInt32 effectCount = magicItem->effectItemList.count;
				for (UInt32 i = 0; i < effectCount; ++i)
				{
					MagicItem::EffectItem* effect = magicItem->effectItemList.entries[i];
					if (!effect || !effect->mgef)
					{
						continue;
					}
					const UInt32 resist = effect->mgef->properties.resistance;
					if (resist == EffectSetting::Properties::kResistFire)
					{
						return kChargeSndrFire;
					}
					if (resist == EffectSetting::Properties::kResistFrost)
					{
						return kChargeSndrIce;
					}
					if (resist == EffectSetting::Properties::kResistShock)
					{
						return kChargeSndrShock;
					}
					if (school < 0)
					{
						school = static_cast<int>(effect->mgef->properties.school);
					}
				}
			}

			switch (school)
			{
			case EffectSetting::Properties::kRestoration: return kChargeSndrHealing;
			case EffectSetting::Properties::kIllusion:    return kChargeSndrIllusion;
			case EffectSetting::Properties::kConjuration: return kChargeSndrConjuration;
			case EffectSetting::Properties::kDestruction: return kChargeSndrFire;
			default: break;
			}

			const UInt32 fallback[6] = {
				kChargeSndrIce, kChargeSndrHealing, kChargeSndrShock,
				kChargeSndrFire, kChargeSndrIllusion, kChargeSndrConjuration
			};
			return fallback[GetTickCount() % 6];
		}

		NiAVObject* GetManualCastHandNode(PlayerCharacter* player, bool offHandIsLeftGameHand)
		{
			if (!player)
			{
				return nullptr;
			}
			const UInt32 nodeIdx = offHandIsLeftGameHand
				? PlayerCharacter::kNode_LeftMeleeWeaponOffsetNode
				: PlayerCharacter::kNode_RightMeleeWeaponOffsetNode;
			return player->nodeList[nodeIdx];
		}

		void StopManualCastChargeSound()
		{
			if (!s_manualCastChargeSoundActive)
			{
				return;
			}
			sub_BSSoundHandle_Stop(&s_manualCastChargeSound);
			s_manualCastChargeSound = VRSoundHandle{};
			s_manualCastChargeSoundActive = false;
		}

		void StartManualCastChargeSound(SpellItem* spell, PlayerCharacter* player, bool offHandIsLeftGameHand)
		{
			// Restart cleanly if one is somehow still playing.
			StopManualCastChargeSound();

			VRSoundHandle* manager = sub_BSAudioManager_GetSingleton();
			if (!manager)
			{
				return;
			}

			const UInt32 sndrId = PickManualCastChargeSndr(spell);
			TESForm* form = LookupFormByID(sndrId);
			BGSSoundDescriptorForm* descriptorForm = form ? DYNAMIC_CAST(form, TESForm, BGSSoundDescriptorForm) : nullptr;
			if (!descriptorForm)
			{
				return;
			}

			// BuildSoundDataFromDescriptor wants the BSISoundDescriptor base sub-object, which lives at
			// offset +0x20 within BGSSoundDescriptorForm (the embedded soundDescriptor interface).
			void* soundDescriptor = &descriptorForm->soundDescriptor;

			VRSoundHandle handle{};
			if (!sub_BSAudioManager_BuildSoundDataFromDescriptor(manager, &handle, soundDescriptor, 0x10))
			{
				return;
			}

			if (NiAVObject* node = GetManualCastHandNode(player, offHandIsLeftGameHand))
			{
				sub_BSSoundHandle_SetObjectToFollow(&handle, node);
			}

			if (sub_BSSoundHandle_Play(&handle))
			{
				s_manualCastChargeSound = handle;
				s_manualCastChargeSoundActive = true;
			}
		}

		// Picks the release SFX for a fire-and-forget spell by element: fire/frost from the magic
		// effect's resistance actor value, illusion from the magic school. Returns 0 for anything else
		// (shock, restoration, conjuration, alteration, etc.) so those release silently.
		UInt32 PickManualCastReleaseSndr(SpellItem* spell)
		{
			if (!spell)
			{
				return 0;
			}
			MagicItem* magicItem = spell;
			int school = -1;
			const UInt32 effectCount = magicItem->effectItemList.count;
			for (UInt32 i = 0; i < effectCount; ++i)
			{
				MagicItem::EffectItem* effect = magicItem->effectItemList.entries[i];
				if (!effect || !effect->mgef)
				{
					continue;
				}
				const UInt32 resist = effect->mgef->properties.resistance;
				if (resist == EffectSetting::Properties::kResistFire)
				{
					return kReleaseSndrFire;
				}
				if (resist == EffectSetting::Properties::kResistFrost)
				{
					return kReleaseSndrFrost;
				}
				if (school < 0)
				{
					school = static_cast<int>(effect->mgef->properties.school);
				}
			}
			if (school == EffectSetting::Properties::kIllusion)
			{
				return kReleaseSndrIllusion;
			}
			return 0;
		}

		// Fires the spell-release SFX once (no looping / no retained handle - the audio engine owns the
		// playback to completion). Only used for fire-and-forget spells that actually cast on release.
		void PlayManualCastReleaseSound(SpellItem* spell, PlayerCharacter* player, bool offHandIsLeftGameHand)
		{
			const UInt32 sndrId = PickManualCastReleaseSndr(spell);
			if (sndrId == 0)
			{
				return;
			}

			VRSoundHandle* manager = sub_BSAudioManager_GetSingleton();
			if (!manager)
			{
				return;
			}

			TESForm* form = LookupFormByID(sndrId);
			BGSSoundDescriptorForm* descriptorForm = form ? DYNAMIC_CAST(form, TESForm, BGSSoundDescriptorForm) : nullptr;
			if (!descriptorForm)
			{
				return;
			}

			void* soundDescriptor = &descriptorForm->soundDescriptor;
			VRSoundHandle handle{};
			if (!sub_BSAudioManager_BuildSoundDataFromDescriptor(manager, &handle, soundDescriptor, 0x10))
			{
				return;
			}
			if (NiAVObject* node = GetManualCastHandNode(player, offHandIsLeftGameHand))
			{
				sub_BSSoundHandle_SetObjectToFollow(&handle, node);
			}
			sub_BSSoundHandle_Play(&handle);
		}

		// Maps a concentration spell to its looping cast SFX by element: fire/frost/shock from the magic
		// effect's resistance actor value, healing/restoration from the magic school. Returns 0 for
		// anything else (alteration drains, etc.) so those concentration spells cast silently.
		UInt32 PickManualCastConcentrationSndr(SpellItem* spell)
		{
			if (!spell)
			{
				return 0;
			}
			MagicItem* magicItem = spell;
			int school = -1;
			const UInt32 effectCount = magicItem->effectItemList.count;
			for (UInt32 i = 0; i < effectCount; ++i)
			{
				MagicItem::EffectItem* effect = magicItem->effectItemList.entries[i];
				if (!effect || !effect->mgef)
				{
					continue;
				}
				const UInt32 resist = effect->mgef->properties.resistance;
				if (resist == EffectSetting::Properties::kResistFire)
				{
					return kConcentrationSndrFire;
				}
				if (resist == EffectSetting::Properties::kResistFrost)
				{
					return kConcentrationSndrFrost;
				}
				if (resist == EffectSetting::Properties::kResistShock)
				{
					return kConcentrationSndrShock;
				}
				if (school < 0)
				{
					school = static_cast<int>(effect->mgef->properties.school);
				}
			}
			if (school == EffectSetting::Properties::kRestoration)
			{
				return kConcentrationSndrHealing;
			}
			return 0;
		}

		void StopManualCastConcentrationSound()
		{
			if (!s_manualCastConcentrationSoundActive)
			{
				return;
			}
			sub_BSSoundHandle_Stop(&s_manualCastConcentrationSound);
			s_manualCastConcentrationSound = VRSoundHandle{};
			s_manualCastConcentrationSoundActive = false;
		}

		// Starts the looping concentration cast SFX (held for the duration of the cast). The SNDR record
		// itself defines the loop; we retain the handle so StopManualCastConcentrationSound can end it.
		void StartManualCastConcentrationSound(SpellItem* spell, PlayerCharacter* player, bool offHandIsLeftGameHand)
		{
			// Restart cleanly if one is somehow still playing.
			StopManualCastConcentrationSound();

			const UInt32 sndrId = PickManualCastConcentrationSndr(spell);
			if (sndrId == 0)
			{
				return;
			}

			VRSoundHandle* manager = sub_BSAudioManager_GetSingleton();
			if (!manager)
			{
				return;
			}

			TESForm* form = LookupFormByID(sndrId);
			BGSSoundDescriptorForm* descriptorForm = form ? DYNAMIC_CAST(form, TESForm, BGSSoundDescriptorForm) : nullptr;
			if (!descriptorForm)
			{
				return;
			}

			void* soundDescriptor = &descriptorForm->soundDescriptor;
			VRSoundHandle handle{};
			if (!sub_BSAudioManager_BuildSoundDataFromDescriptor(manager, &handle, soundDescriptor, 0x10))
			{
				return;
			}

			if (NiAVObject* node = GetManualCastHandNode(player, offHandIsLeftGameHand))
			{
				sub_BSSoundHandle_SetObjectToFollow(&handle, node);
			}

			if (sub_BSSoundHandle_Play(&handle))
			{
				s_manualCastConcentrationSound = handle;
				s_manualCastConcentrationSoundActive = true;
			}
		}

		bool GetOffhandControllerTrigger(bool isLeftVRController, bool& outTrigger)
		{
			outTrigger = false;
			BSOpenVR* openVR = *g_openVR;
			if (!openVR || !openVR->vrSystem)
			{
				return false;
			}
			vr_1_0_12::ETrackedControllerRole role = isLeftVRController
				? vr_1_0_12::ETrackedControllerRole::TrackedControllerRole_LeftHand
				: vr_1_0_12::ETrackedControllerRole::TrackedControllerRole_RightHand;
			vr_1_0_12::TrackedDeviceIndex_t device = openVR->vrSystem->GetTrackedDeviceIndexForControllerRole(role);
			if (device == vr_1_0_12::k_unTrackedDeviceIndexInvalid)
			{
				return false;
			}
			vr_1_0_12::VRControllerState_t state{};
			if (!openVR->vrSystem->GetControllerState(device, &state, sizeof(state)))
			{
				return false;
			}
			const uint64_t triggerMask = 1ull << vr_1_0_12::k_EButton_SteamVR_Trigger;
			outTrigger = (state.ulButtonPressed & triggerMask) != 0 || state.rAxis[1].x > 0.5f;
			return true;
		}

		// Reads the off-hand controller GRIP button. Used to let the player cancel a charging manual cast.
		// outAxisX/outButtons (optional) expose the raw squeeze axis and button bitmask for diagnostics.
		bool GetOffhandControllerGrip(bool isLeftVRController, bool& outGrip, float* outAxisX = nullptr, uint64_t* outButtons = nullptr)
		{
			outGrip = false;
			BSOpenVR* openVR = *g_openVR;
			if (!openVR || !openVR->vrSystem)
			{
				return false;
			}
			vr_1_0_12::ETrackedControllerRole role = isLeftVRController
				? vr_1_0_12::ETrackedControllerRole::TrackedControllerRole_LeftHand
				: vr_1_0_12::ETrackedControllerRole::TrackedControllerRole_RightHand;
			vr_1_0_12::TrackedDeviceIndex_t device = openVR->vrSystem->GetTrackedDeviceIndexForControllerRole(role);
			if (device == vr_1_0_12::k_unTrackedDeviceIndexInvalid)
			{
				return false;
			}
			vr_1_0_12::VRControllerState_t state{};
			if (!openVR->vrSystem->GetControllerState(device, &state, sizeof(state)))
			{
				return false;
			}
			// Grip can come through as a digital button (Vive/WMR) OR an analog squeeze axis (Oculus
			// Touch / Index report grip on rAxis[2], same way the trigger uses rAxis[1]). Accept either.
			const uint64_t gripMask = 1ull << vr_1_0_12::k_EButton_Grip;
			const bool gripButton = (state.ulButtonPressed & gripMask) != 0;
			const bool gripAxis = state.rAxis[2].x > 0.5f || state.rAxis[2].y > 0.5f;
			outGrip = gripButton || gripAxis;
			if (outAxisX)
			{
				*outAxisX = state.rAxis[2].x;
			}
			if (outButtons)
			{
				*outButtons = state.ulButtonPressed;
			}
			return true;
		}

		// Maps a game hand (main/off, already left-handed-mode adjusted) to the physical VR controller.
		bool GameHandToVRController(bool isLeftGameHand)
		{
			return (leftHandedMode != 0) ? !isLeftGameHand : isLeftGameHand;
		}

		void TriggerOffhandHaptic(bool isLeftVRController, unsigned short durationMicroSec)
		{
			BSOpenVR* openVR = *g_openVR;
			if (!openVR || !openVR->vrSystem)
			{
				return;
			}
			vr_1_0_12::ETrackedControllerRole role = isLeftVRController
				? vr_1_0_12::ETrackedControllerRole::TrackedControllerRole_LeftHand
				: vr_1_0_12::ETrackedControllerRole::TrackedControllerRole_RightHand;
			vr_1_0_12::TrackedDeviceIndex_t device = openVR->vrSystem->GetTrackedDeviceIndexForControllerRole(role);
			if (device == vr_1_0_12::k_unTrackedDeviceIndexInvalid)
			{
				return;
			}
			openVR->vrSystem->TriggerHapticPulse(device, 0, durationMicroSec);
		}

		void SetManualOffhandCastingAnim(PlayerCharacter* player, bool isLeftGameHand, bool isCasting)
		{
			if (!player)
			{
				return;
			}
			TESObjectREFR* playerRef = DYNAMIC_CAST(player, Actor, TESObjectREFR);
			VMClassRegistry* registry = (*g_skyrimVM) ? (*g_skyrimVM)->GetClassRegistry() : nullptr;
			if (playerRef && registry)
			{
				BSFixedString castingVar(isLeftGameHand ? "IsCastingLeft" : "IsCastingRight");
				sub_SetAnimationVariableBool(registry, 0, playerRef, &castingVar, isCasting);
			}
		}

		void StopManualOffhandConcentrationCast(PlayerCharacter* player, ActorMagicCaster* caster)
		{
			const bool wasActive = s_manualOffhandConcentrationCasting || s_manualOffhandFireForgetPrimed;

			// Interrupt the engine-side concentration cast we started (requires a live caster).
			if (caster && s_manualOffhandConcentrationCasting)
			{
				CALL_MEMBER_FN(caster, InterruptCast)();
			}

			// CRITICAL: always clear OUR state and the casting animation flag, even if the caster/VM is
			// momentarily unavailable (e.g. the proxy was just unequipped this frame). If we bailed out
			// early and left IsCastingLeft/IsCastingRight set, that flag would leak into - and break -
			// normal vanilla casting the moment the player switches back to spells. None of our manual
			// casting state may survive past the proxy scenario.
			if (wasActive && player)
			{
				SetManualOffhandCastingAnim(player, s_manualOffhandIsLeftGameHand, false);
				StopManualCastChargeSound();
				StopManualCastConcentrationSound();
			}
			s_manualOffhandConcentrationCasting = false;
			s_manualOffhandFireForgetPrimed = false;
		}

		bool CastImmediateOffhandSpell(ActorMagicCaster* spellCaster, SpellItem* spell, PlayerCharacter* player, float alchStrength, bool hostileEffectivenessOnly)
		{
			if (!spellCaster || !spell || !player)
			{
				return false;
			}
			return spellCaster->CastSpellImmediate(
				spell,
				false,
				(spell->data.delivery == SpellItem::Delivery::kSelf) ? player : nullptr,
				alchStrength,
				hostileEffectivenessOnly,
				0.0f,
				player);
		}

		float GetManualOffhandSpellMagickaCost(SpellItem* spell, PlayerCharacter* player)
		{
			if (!spell || !player)
			{
				return 0.0f;
			}
			MagicItem* magicItem = spell;
			float cost = CALL_MEMBER_FN(magicItem, GetEffectiveMagickaCost)(player);
			return (cost > 0.0f) ? cost : 0.0f;
		}

		void ConsumeManualOffhandMagicka(PlayerCharacter* player, float cost)
		{
			if (!player || cost <= 0.0f)
			{
				return;
			}
			player->actorValueOwner.RestoreActorValue(Actor::kDamage, kMagickaActorValue, -cost);
		}

		bool HasManualOffhandMagicka(PlayerCharacter* player, float cost)
		{
			if (!player || cost <= 0.0f)
			{
				return true;
			}
			return player->actorValueOwner.GetCurrent(kMagickaActorValue) >= cost;
		}

		// True when any interactive / input-capturing menu is open (container, chest, crafting station,
		// inventory, magic, barter, dialogue, journal, map, message box, etc.).
		//
		// Why this matters: SkyUI-VR hooks OpenVR's GetControllerState and, while such a menu is up,
		// forwards the controller state into the open Scaleform menu. Our own polling of
		// GetControllerState re-enters that hook from a background job thread and crashes deep inside
		// the menu UI (null deref in externalinterface / handleVRButtonUpdate).
		//
		// We check the actual menu stack by name (MenuManager::IsMenuOpen, a locked table lookup) rather
		// than MenuManager's flag counters. The counter approach is unreliable in VR: the world stays
		// live so crafting stations never set the pause-game flag, while other counters are non-zero
		// during ordinary gameplay (always-open VR overlays) - which would wrongly block casting all the
		// time. The explicit list below is every menu that takes over controller input and would route
		// it through SkyUI; none of them are open during normal gameplay.
		bool IsInputCapturingMenuOpen()
		{
			MenuManager* mm = MenuManager::GetSingleton();
			UIStringHolder* strs = UIStringHolder::GetSingleton();
			if (!mm || !strs)
			{
				return false;
			}

			BSFixedString* menus[] = {
				&strs->containerMenu,
				&strs->inventoryMenu,
				&strs->magicMenu,
				&strs->barterMenu,
				&strs->giftMenu,
				&strs->favoritesMenu,
				&strs->craftingMenu,
				&strs->dialogueMenu,
				&strs->journalMenu,
				&strs->bookMenu,
				&strs->mapMenu,
				&strs->statsMenu,
				&strs->lockpickingMenu,
				&strs->trainingMenu,
				&strs->tweenMenu,
				&strs->sleepWaitMenu,
				&strs->levelUpMenu,
				&strs->quantityMenu,
				&strs->messageBoxMenu,
				&strs->raceSexMenu,
			};

			for (BSFixedString* name : menus)
			{
				if (mm->IsMenuOpen(name))
				{
					return true;
				}
			}
			return false;
		}

		void UpdateManualOffhand2HCasting()
		{
			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			const bool mainHandIsLeftGameHand = (leftHandedMode != 0);
			const bool offHandIsLeftGameHand = !mainHandIsLeftGameHand;

			ActorMagicCaster* spellCaster = player->magicCasters[offHandIsLeftGameHand ? Actor::SlotTypes::kLeftHand : Actor::SlotTypes::kRightHand];

			// Death guard: if the player has died we must immediately drop any in-progress manual cast -
			// otherwise the looping concentration SFX, magicka drain and casting anim flag could leak
			// into the death-cam / reload. Stop everything and bail before polling the controller.
			if (player->IsDead(1))
			{
				StopManualOffhandConcentrationCast(player, spellCaster);
				s_offhandTriggerWasDown = false;
				s_offhandGripWasDown = false;
				return;
			}

			// Main hand must hold a 2H proxy (always manual off-hand cast) OR a proxy shield with manual
			// off-hand casting armed from the first block.
			TESForm* mainObj = player->GetEquippedObject(mainHandIsLeftGameHand);
			const bool twoHandProxyMain = mainObj && ContextForProxyForm(mainObj->formID) != nullptr;
			const bool proxyShieldOffManual = IsProxyShieldOffHandManualCastArmed()
				&& ProxyShieldOffHandManualCastEligible(player);

			if (!twoHandProxyMain && !proxyShieldOffManual)
			{
				if (s_manualOffhandConcentrationCasting || s_manualOffhandFireForgetPrimed)
				{
					StopManualOffhandConcentrationCast(player, spellCaster);
				}
				s_offhandTriggerWasDown = false;
				s_offhandGripWasDown = false;
				return;
			}

			SpellItem* offSpell = offHandIsLeftGameHand ? player->leftHandSpell : player->rightHandSpell;
			if (!offSpell || !spellCaster)
			{
				if (s_manualOffhandConcentrationCasting || s_manualOffhandFireForgetPrimed)
				{
					StopManualOffhandConcentrationCast(player, spellCaster);
				}
				s_offhandTriggerWasDown = false;
				s_offhandGripWasDown = false;
				return;
			}

			// Only now - with an off-hand spell AND a 2H proxy actually equipped - would we poll the
			// controller. But if any interactive menu is open (container, crafting station, inventory,
			// dialogue, ...), polling GetControllerState re-enters SkyUI-VR's menu input hook and
			// crashes inside the Scaleform UI. So drop any in-progress manual cast and bail before
			// touching controller state. Resetting the edges stops anything phantom-firing on close.
			if (IsInputCapturingMenuOpen())
			{
				StopManualOffhandConcentrationCast(player, spellCaster);
				s_offhandTriggerWasDown = false;
				s_offhandGripWasDown = false;
				return;
			}

			bool triggerDown = false;
			GetOffhandControllerTrigger(GameHandToVRController(offHandIsLeftGameHand), triggerDown);

			bool gripDown = false;
			GetOffhandControllerGrip(GameHandToVRController(offHandIsLeftGameHand), gripDown);

			const bool pressedEdge = triggerDown && !s_offhandTriggerWasDown;
			const bool releasedEdge = !triggerDown && s_offhandTriggerWasDown;

			// Holding (or pressing) GRIP while a spell is charging/casting cancels it immediately - the
			// charge stops and a fire-and-forget spell does NOT fire on the subsequent trigger release
			// (its primed flag is cleared here). We test grip as a held level (not just the press edge)
			// so it works whether the player taps grip mid-charge or was already squeezing it. Re-charging
			// requires releasing and pressing the trigger again.
			if (gripDown && (s_manualOffhandFireForgetPrimed || s_manualOffhandConcentrationCasting))
			{
				if (spellCaster)
				{
					CALL_MEMBER_FN(spellCaster, InterruptCast)();
				}
				SetManualOffhandCastingAnim(player, s_manualOffhandIsLeftGameHand, false);
				StopManualCastChargeSound();
				StopManualCastConcentrationSound();
				s_manualOffhandFireForgetPrimed = false;
				s_manualOffhandConcentrationCasting = false;
				LOG_INFO("Weapon Unlocked VR: [2h-cast] grip pressed during charge -> cancelled manual off-hand cast");
				s_offhandTriggerWasDown = triggerDown;
				s_offhandGripWasDown = gripDown;
				return;
			}

			if (pressedEdge)
			{
				const bool concentration = offSpell->data.castingType == SpellItem::CastingType::kConcentration;
				const float spellCost = GetManualOffhandSpellMagickaCost(offSpell, player);
				const float currentMagicka = player->actorValueOwner.GetCurrent(kMagickaActorValue);
				const bool hasMagicka = concentration ? (currentMagicka > 0.0f) : HasManualOffhandMagicka(player, spellCost);

				float alchStrength = 1.0f;
				CannotCastReason castReason = CannotCastReason::kOK;
				const bool canCast = spellCaster->CheckCast(offSpell, false, &alchStrength, &castReason, false);

				if (!hasMagicka)
				{
					// The engine never gets to show its own "not enough magicka" warning here because we
					// cast manually, so surface it ourselves on the press that fails.
					sub_DebugNotification("You do not have enough magicka to cast this spell.", nullptr, true);
				}

				if (hasMagicka && canCast)
				{
					if (concentration)
					{
						// Concentration spells (e.g. Flames) start casting on press and drain per-second.
						// No charge SFX here - that is only for fire-and-forget spells. Instead we start
						// the looping concentration cast SFX, held until the cast ends.
						if (CastImmediateOffhandSpell(spellCaster, offSpell, player, alchStrength, true))
						{
							s_manualOffhandIsLeftGameHand = offHandIsLeftGameHand;
							SetManualOffhandCastingAnim(player, offHandIsLeftGameHand, true);
							s_manualOffhandConcentrationCasting = true;
							s_lastManualOffhandMagickaDrainTime = std::chrono::steady_clock::now();
							StartManualCastConcentrationSound(offSpell, player, offHandIsLeftGameHand);
						}
					}
					else
					{
						// Fire-and-forget spells charge on press, then fire (and pay) on release.
						s_manualOffhandIsLeftGameHand = offHandIsLeftGameHand;
						SetManualOffhandCastingAnim(player, offHandIsLeftGameHand, true);
						s_manualOffhandFireForgetPrimed = true;
						StartManualCastChargeSound(offSpell, player, offHandIsLeftGameHand);
					}
				}
			}
			else if (releasedEdge)
			{
				if (s_manualOffhandFireForgetPrimed)
				{
					const float spellCost = GetManualOffhandSpellMagickaCost(offSpell, player);
					if (!HasManualOffhandMagicka(player, spellCost))
					{
						CALL_MEMBER_FN(spellCaster, InterruptCast)();
					}
					else
					{
						float alchStrength = 1.0f;
						CannotCastReason castReason = CannotCastReason::kOK;
						if (spellCaster->CheckCast(offSpell, false, &alchStrength, &castReason, false))
						{
							if (CastImmediateOffhandSpell(spellCaster, offSpell, player, alchStrength, false))
							{
								ConsumeManualOffhandMagicka(player, spellCost);
								// Spell actually fired (trigger released, not grip-cancelled) - play the
								// element's release SFX. Fire-and-forget only.
								PlayManualCastReleaseSound(offSpell, player, offHandIsLeftGameHand);
							}
							else
							{
								CALL_MEMBER_FN(spellCaster, InterruptCast)();
							}
						}
					}
				}
				StopManualOffhandConcentrationCast(player, spellCaster);
			}

			// Per-frame magicka drain while a concentration spell is being held.
			if (s_manualOffhandConcentrationCasting && triggerDown)
			{
				const auto now = std::chrono::steady_clock::now();
				const float costPerSec = GetManualOffhandSpellMagickaCost(offSpell, player);
				if (costPerSec > 0.0f)
				{
					const float dtSec = std::chrono::duration_cast<std::chrono::duration<float>>(
						now - s_lastManualOffhandMagickaDrainTime).count();
					s_lastManualOffhandMagickaDrainTime = now;

					const float drain = costPerSec * (dtSec > 0.0f ? dtSec : 0.0f);
					const float currentMagicka = player->actorValueOwner.GetCurrent(kMagickaActorValue);

					if (currentMagicka <= 0.0f || drain >= currentMagicka)
					{
						if (currentMagicka > 0.0f)
						{
							player->actorValueOwner.RestoreActorValue(Actor::kDamage, kMagickaActorValue, -currentMagicka);
						}
						StopManualOffhandConcentrationCast(player, spellCaster);
					}
					else if (drain > 0.0f)
					{
						player->actorValueOwner.RestoreActorValue(Actor::kDamage, kMagickaActorValue, -drain);
					}
				}
			}

			// Continuous haptic feedback while the off-hand trigger is held during an active cast:
			// charging a fire-and-forget spell, or streaming a concentration spell. Re-issued each frame;
			// once the trigger is released the casting flags clear, so pulses stop automatically.
			const bool activelyCasting = s_manualOffhandFireForgetPrimed || s_manualOffhandConcentrationCasting;
			if (triggerDown && activelyCasting)
			{
				TriggerOffhandHaptic(GameHandToVRController(offHandIsLeftGameHand), kManualCastHapticMicroSec);
			}

			s_offhandTriggerWasDown = triggerDown;
			s_offhandGripWasDown = gripDown;
		}

		void StopManualOffShieldMainConcentrationCast(PlayerCharacter* player, ActorMagicCaster* caster)
		{
			const bool wasActive = s_manualOffShieldMainConcentrationCasting || s_manualOffShieldMainFireForgetPrimed;

			if (caster && s_manualOffShieldMainConcentrationCasting)
			{
				CALL_MEMBER_FN(caster, InterruptCast)();
			}

			if (wasActive && player)
			{
				SetManualOffhandCastingAnim(player, s_manualOffShieldMainIsLeftGameHand, false);
				StopManualCastChargeSound();
				StopManualCastConcentrationSound();
			}
			s_manualOffShieldMainConcentrationCasting = false;
			s_manualOffShieldMainFireForgetPrimed = false;
		}

		void UpdateManualMainHandOffShieldCasting()
		{
			if (!IsOffHandShieldMainHandManualCastArmed())
			{
				return;
			}

			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			const bool mainHandIsLeftGameHand = (leftHandedMode != 0);

			ActorMagicCaster* spellCaster = player->magicCasters[mainHandIsLeftGameHand ? Actor::SlotTypes::kLeftHand : Actor::SlotTypes::kRightHand];

			if (player->IsDead(1))
			{
				DisarmOffHandShieldMainHandManualCast();
				return;
			}

			if (!OffHandShieldMainHandManualCastEligible(player))
			{
				DisarmOffHandShieldMainHandManualCast();
				return;
			}

			SpellItem* mainSpell = mainHandIsLeftGameHand ? player->leftHandSpell : player->rightHandSpell;
			if (!mainSpell || !spellCaster)
			{
				StopManualOffShieldMainConcentrationCast(player, spellCaster);
				s_offShieldMainTriggerWasDown = false;
				s_offShieldMainGripWasDown = false;
				return;
			}

			if (IsInputCapturingMenuOpen())
			{
				StopManualOffShieldMainConcentrationCast(player, spellCaster);
				s_offShieldMainTriggerWasDown = false;
				s_offShieldMainGripWasDown = false;
				return;
			}

			bool triggerDown = false;
			GetOffhandControllerTrigger(GameHandToVRController(mainHandIsLeftGameHand), triggerDown);

			bool gripDown = false;
			GetOffhandControllerGrip(GameHandToVRController(mainHandIsLeftGameHand), gripDown);

			const bool pressedEdge = triggerDown && !s_offShieldMainTriggerWasDown;
			const bool releasedEdge = !triggerDown && s_offShieldMainTriggerWasDown;

			if (gripDown && (s_manualOffShieldMainFireForgetPrimed || s_manualOffShieldMainConcentrationCasting))
			{
				if (spellCaster)
				{
					CALL_MEMBER_FN(spellCaster, InterruptCast)();
				}
				SetManualOffhandCastingAnim(player, s_manualOffShieldMainIsLeftGameHand, false);
				StopManualCastChargeSound();
				StopManualCastConcentrationSound();
				s_manualOffShieldMainFireForgetPrimed = false;
				s_manualOffShieldMainConcentrationCasting = false;
				LOG_INFO("Weapon Unlocked VR: [block+spell] grip pressed during charge -> cancelled manual main-hand cast");
				s_offShieldMainTriggerWasDown = triggerDown;
				s_offShieldMainGripWasDown = gripDown;
				return;
			}

			if (pressedEdge)
			{
				const bool concentration = mainSpell->data.castingType == SpellItem::CastingType::kConcentration;
				const float spellCost = GetManualOffhandSpellMagickaCost(mainSpell, player);
				const float currentMagicka = player->actorValueOwner.GetCurrent(kMagickaActorValue);
				const bool hasMagicka = concentration ? (currentMagicka > 0.0f) : HasManualOffhandMagicka(player, spellCost);

				float alchStrength = 1.0f;
				CannotCastReason castReason = CannotCastReason::kOK;
				const bool canCast = spellCaster->CheckCast(mainSpell, false, &alchStrength, &castReason, false);

				if (!hasMagicka)
				{
					sub_DebugNotification("You do not have enough magicka to cast this spell.", nullptr, true);
				}

				if (hasMagicka && canCast)
				{
					if (concentration)
					{
						if (CastImmediateOffhandSpell(spellCaster, mainSpell, player, alchStrength, true))
						{
							s_manualOffShieldMainIsLeftGameHand = mainHandIsLeftGameHand;
							SetManualOffhandCastingAnim(player, mainHandIsLeftGameHand, true);
							s_manualOffShieldMainConcentrationCasting = true;
							s_lastManualOffShieldMainMagickaDrainTime = std::chrono::steady_clock::now();
							StartManualCastConcentrationSound(mainSpell, player, mainHandIsLeftGameHand);
						}
					}
					else
					{
						s_manualOffShieldMainIsLeftGameHand = mainHandIsLeftGameHand;
						SetManualOffhandCastingAnim(player, mainHandIsLeftGameHand, true);
						s_manualOffShieldMainFireForgetPrimed = true;
						StartManualCastChargeSound(mainSpell, player, mainHandIsLeftGameHand);
					}
				}
			}
			else if (releasedEdge)
			{
				if (s_manualOffShieldMainFireForgetPrimed)
				{
					const float spellCost = GetManualOffhandSpellMagickaCost(mainSpell, player);
					if (!HasManualOffhandMagicka(player, spellCost))
					{
						CALL_MEMBER_FN(spellCaster, InterruptCast)();
					}
					else
					{
						float alchStrength = 1.0f;
						CannotCastReason castReason = CannotCastReason::kOK;
						if (spellCaster->CheckCast(mainSpell, false, &alchStrength, &castReason, false))
						{
							if (CastImmediateOffhandSpell(spellCaster, mainSpell, player, alchStrength, false))
							{
								ConsumeManualOffhandMagicka(player, spellCost);
								PlayManualCastReleaseSound(mainSpell, player, mainHandIsLeftGameHand);
							}
							else
							{
								CALL_MEMBER_FN(spellCaster, InterruptCast)();
							}
						}
					}
				}
				StopManualOffShieldMainConcentrationCast(player, spellCaster);
			}

			if (s_manualOffShieldMainConcentrationCasting && triggerDown)
			{
				const auto now = std::chrono::steady_clock::now();
				const float costPerSec = GetManualOffhandSpellMagickaCost(mainSpell, player);
				if (costPerSec > 0.0f)
				{
					const float dtSec = std::chrono::duration_cast<std::chrono::duration<float>>(
						now - s_lastManualOffShieldMainMagickaDrainTime).count();
					s_lastManualOffShieldMainMagickaDrainTime = now;

					const float drain = costPerSec * (dtSec > 0.0f ? dtSec : 0.0f);
					const float currentMagicka = player->actorValueOwner.GetCurrent(kMagickaActorValue);

					if (currentMagicka <= 0.0f || drain >= currentMagicka)
					{
						if (currentMagicka > 0.0f)
						{
							player->actorValueOwner.RestoreActorValue(Actor::kDamage, kMagickaActorValue, -currentMagicka);
						}
						StopManualOffShieldMainConcentrationCast(player, spellCaster);
					}
					else if (drain > 0.0f)
					{
						player->actorValueOwner.RestoreActorValue(Actor::kDamage, kMagickaActorValue, -drain);
					}
				}
			}

			const bool activelyCasting = s_manualOffShieldMainFireForgetPrimed || s_manualOffShieldMainConcentrationCasting;
			if (triggerDown && activelyCasting)
			{
				TriggerOffhandHaptic(GameHandToVRController(mainHandIsLeftGameHand), kManualCastHapticMicroSec);
			}

			s_offShieldMainTriggerWasDown = triggerDown;
			s_offShieldMainGripWasDown = gripDown;
		}

		// The casting work runs on the game's task thread (safer than the HIGGS pre-physics callback
		// thread). The atomic guard stops more than one task being queued per frame.
		std::atomic_bool s_manualOffhand2HCastingTaskQueued{ false };

		class ManualOffhand2HCastingTask : public TaskDelegate
		{
		public:
			virtual void Run() override
			{
				UpdateManualMainHandOffShieldCasting();
				UpdateManualOffhand2HCasting();
				s_manualOffhand2HCastingTaskQueued.store(false, std::memory_order_release);
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};
	}

	void TickGrabEquip2HDrawMaintenanceImpl()
	{
		if (g_twoHandedProxiesDisabled || s_grabEquip2HDrawMaintenanceFrames <= 0)
		{
			return;
		}

		PlayerCharacter* player = *g_thePlayer;
		if (!player)
		{
			s_grabEquip2HDrawMaintenanceFrames = 0;
			return;
		}

		if (!ShouldAllowGrabEquip2HDrawMaintenance(player))
		{
			return;
		}

		EnsurePlayerWeaponDrawn(player);
		--s_grabEquip2HDrawMaintenanceFrames;
	}

	void SetupGreatswordEitherHandLog()
	{
		// If FalseEdgeVR.dll is in the load order, it provides the 2H weapon experience. Skip registering
		// our 2H proxy handler entirely so greatswords, warhammers and battleaxes are left to Fake Edge;
		// only the shield proxies remain active in this plugin.
		g_twoHandedProxiesDisabled = IsFalseEdgeVRPresent();
		if (g_twoHandedProxiesDisabled)
		{
			LOG_INFO("Weapon Unlocked VR: FalseEdgeVR FOUND in load order - DISABLING 2H weapons (greatsword, warhammer, battleaxe). Shields only.");
			return;
		}

		LOG_INFO("Weapon Unlocked VR: FalseEdgeVR NOT found in load order - ENABLING 2H weapons (greatsword, warhammer, battleaxe).");

		EventDispatcherList* dispatcherList = GetEventDispatcherList();
		if (dispatcherList)
		{
			dispatcherList->unk4D0.AddEventSink(WeaponEquipEventHandler::GetSingleton());
			LOG_INFO("Weapon Unlocked VR: Registered 2H either-hand proxy handler (greatsword, warhammer, battleaxe).");
		}
		else
		{
			_ERROR("Weapon Unlocked VR: Failed to register 2H either-hand handlers.");
		}
	}

	void CleanupProxyGreatswordOnLoad()
	{
		if (g_twoHandedProxiesDisabled)
		{
			return;
		}

		PlayerCharacter* player = *g_thePlayer;
		if (!player || !g_task)
		{
			return;
		}

		s_mainProxyOffSpellCombo = false;

		for (Weapon2HProxy* w : s_contexts)
		{
			// A fresh load starts with no active proxy; reset transient runtime state.
			w->activeFormId = 0;
			w->pendingStow = false;
			g_task->AddTask(new CleanupStrayProxyTask(w, player->formID, w->GetProxyFormId(), 60));
		}
	}

	// Per-frame poll (spell equips don't fire TESEquipEvent, so we can't rely on the equip handler):
	// logs once whenever a 2H proxy (greatsword/warhammer/battleaxe) is held in the MAIN hand while a
	// spell is readied in the OFF hand. Edge-detected so it fires on the false->true transition only.
	void Poll2HWeaponMainHandWithOffHandSpell()
	{
		if (g_twoHandedProxiesDisabled)
		{
			return;
		}

		PlayerCharacter* player = *g_thePlayer;
		if (!player)
		{
			return;
		}

		// Hand -> game-hand mapping (left-handed mode swaps which physical hand is "main").
		const bool mainHandIsLeftGameHand = (leftHandedMode != 0);
		const bool offHandIsLeftGameHand = !mainHandIsLeftGameHand;

		// Main hand must currently hold one of our 2H proxies.
		TESForm* mainObj = player->GetEquippedObject(mainHandIsLeftGameHand);
		Weapon2HProxy* proxyCtx = mainObj ? ContextForProxyForm(mainObj->formID) : nullptr;

		// Off hand must currently have a spell readied.
		SpellItem* offSpell = offHandIsLeftGameHand ? player->leftHandSpell : player->rightHandSpell;

		const bool combo = (proxyCtx != nullptr) && (offSpell != nullptr);

		if (combo && !s_mainProxyOffSpellCombo)
		{
			const char* spellName = offSpell->fullName.GetName();
			LOG_INFO("Weapon Unlocked VR: [2h+spell] %s proxy \"%s\" (original %08X) in main hand + spell \"%s\" (%08X) in off hand",
				proxyCtx->tag, GetFormName(mainObj), proxyCtx->activeFormId,
				(spellName && spellName[0] != '\0') ? spellName : "<unnamed>", offSpell->formID);
		}

		s_mainProxyOffSpellCombo = combo;
	}

	bool IsManaged2HProxyForm(UInt32 formID)
	{
		return formID != 0 && ContextForProxyForm(formID) != nullptr;
	}

	UInt32 GetActive2HProxyOriginalFormId(UInt32 proxyFormId)
	{
		Weapon2HProxy* w = ContextForProxyForm(proxyFormId);
		return w ? w->activeFormId : 0;
	}

	bool IsInternal2HProxyUnequipExpected(UInt32 proxyFormId)
	{
		Weapon2HProxy* w = ContextForProxyForm(proxyFormId);
		return w && w->internalProxyUnequipExpected > 0;
	}

	bool Is2HProxyStowPending(UInt32 proxyFormId)
	{
		Weapon2HProxy* w = ContextForProxyForm(proxyFormId);
		return w && w->pendingStow;
	}

	void Complete2HProxyStowRestore(UInt32 proxyFormId, Actor* actor)
	{
		Weapon2HProxy* w = ContextForProxyForm(proxyFormId);
		if (w && actor)
		{
			HandleProxyWeaponUnequipped(*w, actor);
		}
	}

	void Cancel2HProxyPendingStow(UInt32 proxyFormId)
	{
		Weapon2HProxy* w = ContextForProxyForm(proxyFormId);
		if (w)
		{
			w->pendingStow = false;
		}
	}

	// Per-frame entry point (called from the shared HIGGS pre-physics frame loop): queues the manual
	// off-hand casting update onto the game task thread. Lets the player cast an off-hand spell while a
	// 2H proxy (which the engine treats as two-handed) is held in the main hand.
	void Tick2HManualOffhandCasting()
	{
		const bool shieldMainManualCast = IsOffHandShieldMainHandManualCastArmed();
		const bool proxyShieldOffManualCast = IsProxyShieldOffHandManualCastArmed();
		if (g_twoHandedProxiesDisabled && !shieldMainManualCast && !proxyShieldOffManualCast)
		{
			return;
		}

		if (g_task && !s_manualOffhand2HCastingTaskQueued.exchange(true, std::memory_order_acq_rel))
		{
			g_task->AddTask(new ManualOffhand2HCastingTask());
		}
	}

	void StopOffHandShieldMainHandManualCast()
	{
		PlayerCharacter* player = *g_thePlayer;
		const bool mainHandIsLeftGameHand = (leftHandedMode != 0);
		ActorMagicCaster* spellCaster = nullptr;
		if (player)
		{
			spellCaster = player->magicCasters[mainHandIsLeftGameHand ? Actor::SlotTypes::kLeftHand : Actor::SlotTypes::kRightHand];
		}

		StopManualOffShieldMainConcentrationCast(player, spellCaster);
		s_offShieldMainTriggerWasDown = false;
		s_offShieldMainGripWasDown = false;
	}

	void StopProxyShieldOffHandManualCast()
	{
		PlayerCharacter* player = *g_thePlayer;
		const bool mainHandIsLeftGameHand = (leftHandedMode != 0);
		const bool offHandIsLeftGameHand = !mainHandIsLeftGameHand;
		ActorMagicCaster* spellCaster = nullptr;
		if (player)
		{
			spellCaster = player->magicCasters[offHandIsLeftGameHand ? Actor::SlotTypes::kLeftHand : Actor::SlotTypes::kRightHand];
		}

		StopManualOffhandConcentrationCast(player, spellCaster);
		s_offhandTriggerWasDown = false;
		s_offhandGripWasDown = false;
	}

	// SKSE co-save SAVE: persist, per weapon type, the original weapon the active proxy stands in for
	// (0 if none).
	void GreatswordWriteSaveRecord(SKSESerializationInterface* intfc)
	{
		if (!intfc || g_twoHandedProxiesDisabled)
		{
			return;
		}
		for (Weapon2HProxy* w : s_contexts)
		{
			if (intfc->OpenRecord(w->recordType, kProxyRecordVersion))
			{
				const UInt32 id = w->activeFormId;
				intfc->WriteRecordData(&id, sizeof(id));
				LOG_INFO("Weapon Unlocked VR: [%s][save] persisted active weapon form %08X to co-save", w->tag, id);
			}
		}
	}

	// SKSE co-save LOAD: handle a single record - returns true if it was one of ours.
	bool GreatswordHandleLoadRecord(SKSESerializationInterface* intfc, UInt32 type, UInt32 length)
	{
		if (g_twoHandedProxiesDisabled)
		{
			return false;
		}

		for (Weapon2HProxy* w : s_contexts)
		{
			if (type != w->recordType)
			{
				continue;
			}

			UInt32 savedId = 0;
			if (length >= sizeof(savedId) && intfc->ReadRecordData(&savedId, sizeof(savedId)) == sizeof(savedId))
			{
				UInt32 resolvedId = 0;
				if (savedId != 0 && intfc->ResolveFormId(savedId, &resolvedId))
				{
					w->persistedFormId = resolvedId;
				}
				LOG_INFO("Weapon Unlocked VR: [%s][load] recovered persisted weapon form %08X (resolved %08X)", w->tag, savedId, w->persistedFormId);
			}
			return true;
		}
		return false;
	}

	// SKSE REVERT: fires before a load / on new game. Clear stale persisted state.
	void GreatswordResetPersisted()
	{
		for (Weapon2HProxy* w : s_contexts)
		{
			w->persistedFormId = 0;
		}
	}

	bool RestoreSoftHidden2HWeapon(Actor* actor, UInt32 weaponFormId)
	{
		TESForm* form = LookupFormByID(weaponFormId);
		return form && RestoreHiddenInventoryEntry(actor, form);
	}

	// ---- Swap Drop & Hold Redux integration --------------------------------------------------------
	// SDHR's post-equip callback fires too late (it already EquipItem'd the original 2H weapon), so
	// the first TESEquipEvent always misses hand intent. Register an intercept callback instead: SDHR
	// calls it after pickup but BEFORE its default equip. We arm holster-style intent and run
	// EquipOriginalItemViaIntentPipeline - the same route as spellwheel orb / shoulder holster - then
	// return true so SDHR skips equipping the raw 2H record.
	//
	// Trigger-hold drop: SDHR unequips the equipped PROXY, PlaceAtMe's it, and RemoveItem's the proxy.
	// Our unequip handler would then "stow" and restore the soft-hidden original -> inventory duplicate.
	// On kTriggerHoldDropped we cancel that stow, purge the soft-hidden original, and remember the
	// world drop so a later grab can re-enter the proxy pipeline.
	static bool ResolveSwapDrop2HOriginalForm(
		const SwapDropAndHoldReduxAPI::WeaponHandEvent& event,
		TESForm*& outOriginalForm,
		Weapon2HProxy*& outProxy)
	{
		outOriginalForm = nullptr;
		outProxy = nullptr;

		TESForm* form = LookupFormByID(event.weaponFormID);
		if (!form)
		{
			return false;
		}

		UInt32 originalFormId = event.weaponFormID;
		if (IsManaged2HProxyForm(event.weaponFormID))
		{
			originalFormId = GetActive2HProxyOriginalFormId(event.weaponFormID);
			if (originalFormId == 0
				&& s_swapDropDroppedOriginalFormId != 0
				&& (event.weaponFormID == s_swapDropDroppedProxyFormId
					|| (event.weaponRefID != 0 && event.weaponRefID == s_swapDropDroppedRefId)))
			{
				originalFormId = s_swapDropDroppedOriginalFormId;
			}
			if (originalFormId == 0)
			{
				Weapon2HProxy* proxyCtx = ContextForProxyForm(event.weaponFormID);
				if (proxyCtx)
				{
					originalFormId = proxyCtx->persistedFormId;
				}
			}
			if (originalFormId == 0)
			{
				return false;
			}
			form = LookupFormByID(originalFormId);
		}

		TESObjectWEAP* weapon = form ? DYNAMIC_CAST(form, TESForm, TESObjectWEAP) : nullptr;
		const bool is2HType = weapon &&
			(weapon->gameData.type == TESObjectWEAP::GameData::kType_TwoHandSword ||
				weapon->gameData.type == TESObjectWEAP::GameData::kType_TwoHandAxe);
		outProxy = is2HType ? ContextForOriginal(form) : nullptr;
		if (!outProxy)
		{
			return false;
		}

		outOriginalForm = form;
		return true;
	}

	static bool PrepareDroppedProxyInventoryForGrabEquip(Actor* actor, UInt32 proxyFormId, TESForm* originalForm)
	{
		TESObjectREFR* actorRef = actor ? DYNAMIC_CAST(actor, Actor, TESObjectREFR) : nullptr;
		if (!actor || !actorRef || !originalForm)
		{
			return false;
		}

		TESForm* proxyForm = proxyFormId ? LookupFormByID(proxyFormId) : nullptr;
		if (proxyForm)
		{
			InventoryEntryData* proxyEntry = FindInventoryEntry(actor, proxyForm);
			if (proxyEntry)
			{
				const SInt32 count = proxyEntry->countDelta > 0 ? proxyEntry->countDelta : 1;
				if (proxyEntry->countDelta <= 0)
				{
					proxyEntry->countDelta = 1;
				}
				RemoveItemFromInventory(actorRef, proxyForm, count, true);
				LOG_INFO("Weapon Unlocked VR: [swapdrop] re-grab of dropped 2H proxy %08X - removed proxy from inventory before original pipeline",
					proxyFormId);
			}
		}

		if (!IsItemInInventory(actor, originalForm))
		{
			AddItemToInventory(actorRef, originalForm, 1, true);
			LOG_INFO("Weapon Unlocked VR: [swapdrop] re-grab of dropped 2H proxy - added original %08X to inventory for pipeline",
				originalForm->formID);
		}

		return true;
	}

	static void OnSwapDropTriggerHoldDropped(const SwapDropAndHoldReduxAPI::WeaponHandEvent& event)
	{
		if (event.eventType != SwapDropAndHoldReduxAPI::kTriggerHoldDropped)
		{
			return;
		}

		if (!IsManaged2HProxyForm(event.weaponFormID))
		{
			return;
		}

		Weapon2HProxy* w = ContextForProxyForm(event.weaponFormID);
		PlayerCharacter* player = *g_thePlayer;
		if (!w || !player)
		{
			return;
		}

		// Cancel the deferred stow restore that would put the soft-hidden original back in inventory.
		w->pendingStow = false;

		const UInt32 originalFormId = (w->activeFormId != 0) ? w->activeFormId : w->persistedFormId;
		TESForm* originalForm = originalFormId ? LookupFormByID(originalFormId) : nullptr;
		TESObjectREFR* actorRef = DYNAMIC_CAST(player, Actor, TESObjectREFR);

		s_swapDropDroppedRefId = event.weaponRefID;
		s_swapDropDroppedProxyFormId = event.weaponFormID;
		s_swapDropDroppedOriginalFormId = originalFormId;
		w->activeFormId = 0;

		if (originalForm && actorRef)
		{
			// Soft-hidden (or moreHUD-suppressed) original must leave inventory - the weapon now exists
			// as SDHR's world drop (proxy form with the original's mesh/name).
			RestoreHiddenInventoryEntry(player, originalForm);
			InventoryEntryData* entry = FindInventoryEntry(player, originalForm);
			if (entry)
			{
				if (entry->countDelta <= 0)
				{
					entry->countDelta = 1;
				}
				const SInt32 count = entry->countDelta > 0 ? entry->countDelta : 1;
				RemoveItemFromInventory(actorRef, originalForm, count, true);
				LOG_INFO("Weapon Unlocked VR: [swapdrop] trigger-hold drop of 2H PROXY %08X - purged original %08X from inventory (world drop keeps the weapon, ref %08X)",
					event.weaponFormID, originalFormId, event.weaponRefID);
			}
			else
			{
				LOG_INFO("Weapon Unlocked VR: [swapdrop] trigger-hold drop of 2H PROXY %08X - original %08X already absent from inventory (ref %08X)",
					event.weaponFormID, originalFormId, event.weaponRefID);
			}
		}
		else
		{
			LOG_INFO("Weapon Unlocked VR: [swapdrop] trigger-hold drop of 2H PROXY %08X - no original to purge (ref %08X)",
				event.weaponFormID, event.weaponRefID);
		}

		RefreshPlayerInventoryView(player);
	}

	static bool OnSwapDropGrabEquipIntercept(const SwapDropAndHoldReduxAPI::WeaponHandEvent& event)
	{
		if (event.eventType != SwapDropAndHoldReduxAPI::kWeaponGrabEquipped &&
			event.eventType != SwapDropAndHoldReduxAPI::kSwapPullComplete)
		{
			return false;
		}

		TESForm* originalForm = nullptr;
		Weapon2HProxy* w = nullptr;
		if (!ResolveSwapDrop2HOriginalForm(event, originalForm, w))
		{
			return false;
		}

		const UInt32 originalFormId = originalForm->formID;
		const bool isSwap = event.eventType == SwapDropAndHoldReduxAPI::kSwapPullComplete;
		const bool fromDroppedProxy = IsManaged2HProxyForm(event.weaponFormID)
			&& s_swapDropDroppedOriginalFormId == originalFormId
			&& (event.weaponFormID == s_swapDropDroppedProxyFormId
				|| (event.weaponRefID != 0 && event.weaponRefID == s_swapDropDroppedRefId));

		PlayerCharacter* player = *g_thePlayer;
		if (!player)
		{
			return false;
		}

		const bool intendedMainHand = !VRControllerIsOffHand(event.isLeftVRController);

		if (isSwap)
		{
			if (w->activeFormId != originalFormId)
			{
				return false;
			}

			LOG_INFO("Weapon Unlocked VR: [swapdrop] intercepting cross-body swap for original %08X -> proxy hand swap (%s hand, VR %s)",
				originalFormId,
				intendedMainHand ? "main" : "off",
				event.isLeftVRController ? "LEFT" : "RIGHT");
			StartOriginal2HHandSwap(*w, player, originalFormId, intendedMainHand);
			return true;
		}

		if (w->activeFormId == originalFormId)
		{
			return false;
		}

		if (fromDroppedProxy)
		{
			if (!PrepareDroppedProxyInventoryForGrabEquip(player, event.weaponFormID, originalForm))
			{
				return false;
			}
			ClearSwapDropDroppedMapping();
		}

		const char* action = fromDroppedProxy ? "grab equip (dropped proxy)" : "grab equip";
		const bool hadWorldGrabRef = event.weaponRefID != 0;
		if (hadWorldGrabRef)
		{
			s_swapDropPendingGrabRefId = event.weaponRefID;
		}
		BeginSwapDropGrabEquip2HDrawMaintenance(hadWorldGrabRef);
		LOG_INFO("Weapon Unlocked VR: [swapdrop] intercepting %s for original %08X -> spellwheel/holster proxy pipeline (%s hand, VR %s)",
			action,
			originalFormId,
			intendedMainHand ? "main" : "off",
			event.isLeftVRController ? "LEFT" : "RIGHT");
		EquipOriginalItemViaIntentPipeline(player, originalForm, intendedMainHand, event.isLeftVRController);
		return true;
	}

	static void OnSwapDropWeaponHandEvent(const SwapDropAndHoldReduxAPI::WeaponHandEvent& event)
	{
		if (event.eventType != SwapDropAndHoldReduxAPI::kWeaponGrabEquipped &&
			event.eventType != SwapDropAndHoldReduxAPI::kSwapPullComplete &&
			event.eventType != SwapDropAndHoldReduxAPI::kTriggerHoldDropped)
		{
			return;
		}

		TESForm* form = LookupFormByID(event.weaponFormID);
		if (!form)
		{
			return;
		}

		const bool isProxy = IsManaged2HProxyForm(event.weaponFormID);
		TESObjectWEAP* weapon = DYNAMIC_CAST(form, TESForm, TESObjectWEAP);
		const bool is2HType = weapon &&
			(weapon->gameData.type == TESObjectWEAP::GameData::kType_TwoHandSword ||
				weapon->gameData.type == TESObjectWEAP::GameData::kType_TwoHandAxe);

		if (!isProxy && !is2HType)
		{
			return;
		}

		const char* action = "unknown";
		if (event.eventType == SwapDropAndHoldReduxAPI::kWeaponGrabEquipped)
		{
			action = "grab equip";
		}
		else if (event.eventType == SwapDropAndHoldReduxAPI::kSwapPullComplete)
		{
			action = "cross-body swap";
		}
		else if (event.eventType == SwapDropAndHoldReduxAPI::kTriggerHoldDropped)
		{
			action = "trigger-hold drop";
		}

		if (isProxy)
		{
			UInt32 originalFormId = GetActive2HProxyOriginalFormId(event.weaponFormID);
			if (originalFormId == 0 && s_swapDropDroppedOriginalFormId != 0
				&& event.weaponFormID == s_swapDropDroppedProxyFormId)
			{
				originalFormId = s_swapDropDroppedOriginalFormId;
			}
			TESForm* originalForm = originalFormId ? LookupFormByID(originalFormId) : nullptr;
			LOG_INFO("Weapon Unlocked VR: [swapdrop] %s attempted on 2H PROXY %08X \"%s\" (original %08X \"%s\") - VR %s controller, dest game hand %s (src %s), ref %08X, pull %.1f",
				action,
				event.weaponFormID, GetFormName(form),
				originalFormId, GetFormName(originalForm),
				event.isLeftVRController ? "LEFT" : "RIGHT",
				event.isLeftGameHand ? "LEFT" : "RIGHT",
				event.sourceIsLeftGameHand ? "LEFT" : "RIGHT",
				event.weaponRefID, event.pullSpeed);
		}
		else
		{
			LOG_INFO("Weapon Unlocked VR: [swapdrop] %s attempted on 2H weapon %08X \"%s\" - VR %s controller, dest game hand %s (src %s), ref %08X, pull %.1f",
				action,
				event.weaponFormID, GetFormName(form),
				event.isLeftVRController ? "LEFT" : "RIGHT",
				event.isLeftGameHand ? "LEFT" : "RIGHT",
				event.sourceIsLeftGameHand ? "LEFT" : "RIGHT",
				event.weaponRefID, event.pullSpeed);
		}
	}

	void RegisterSwapDropAndHold2HLogging(SwapDropAndHoldReduxAPI::ISwapDropAndHoldReduxInterface001* api)
	{
		if (!api)
		{
			return;
		}

		static bool s_registered = false;
		if (s_registered)
		{
			return;
		}
		s_registered = true;

		api->AddWeaponGrabEquipInterceptCallback(OnSwapDropGrabEquipIntercept);
		api->AddTriggerHoldDroppedCallback(OnSwapDropTriggerHoldDropped);
		api->AddWeaponHandEventCallback(OnSwapDropWeaponHandEvent);
		_MESSAGE("Weapon Unlocked VR: registered Swap Drop & Hold Redux 2H grab-equip / drop / swap intercept + logging.");
	}

	void TickGrabEquip2HDrawMaintenance()
	{
		TickGrabEquip2HDrawMaintenanceImpl();
	}
}
