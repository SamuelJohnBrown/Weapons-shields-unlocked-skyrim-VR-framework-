#include "ShieldMainHandLog.h"

#include "config.h"
#include "ControllerStateCache.h"
#include "MenuSafety.h"
#include "Engine.h"
#include "spellwheelinterface001.h"
#include "HandEquipIntent.h"
#include "2hWeaponsEitherHand.h"
#include "ShoulderHolster.h"
#include "WeaponThrowDetect.h"
#include "swapdropandholdreduxinterface001.h"

#include "skse64/GameData.h"
#include "skse64/GameEvents.h"
#include "skse64/GameExtraData.h"
#include "skse64/GameObjects.h"
#include "skse64/GameReferences.h"
#include "skse64/GameRTTI.h"
#include "skse64/GameForms.h"
#include "skse64/GameFormComponents.h"
#include "skse64/GameVR.h"
#include "skse64/GameMenus.h"
#include "skse64/gamethreads.h"
#include "skse64/PapyrusVM.h"
#include "skse64/NiObjects.h"
#include "skse64/NiNodes.h"

#include <chrono>
#include <thread>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdarg>
#include <shlobj.h>

namespace BarebonesVR
{
	extern SKSETaskInterface* g_task;

	namespace
	{
		// ===================================================================================
		// FREEZE BREADCRUMB TRACER (diagnostic - remove once the hard-freeze is found).
		//
		// Writes to its OWN file ("Weapon Unlocked VR.freezetrace.log" next to the main log)
		// and fflush()es after EVERY line. On a hard lock the OS buffer would normally swallow
		// the last lines of the main SKSE log, but here the last flushed line names the exact
		// function that was running when the game froze - including WHICH thread:
		//   - "t<N> > X"        = per-frame HIGGS pre-physics step (PHYSICS thread)
		//   - "[gt] X"          = a deferred task (GAME thread)
		// If the trace stops on a "t<N> > X" line with no "tick complete", the hang is in X on
		// the physics thread. If it stops on a "[gt] ... before" with no "after", it's that
		// game-thread equip step. Armed for a bounded window after each equip so it stays silent
		// and cheap during normal play.
		// ===================================================================================
		FILE* s_traceFile = nullptr;
		bool s_traceOpenTried = false;
		int s_traceFramesLeft = 0;
		unsigned long long s_traceTick = 0;

		FILE* TraceFile()
		{
			if (!s_traceFile && !s_traceOpenTried)
			{
				s_traceOpenTried = true;
				char path[MAX_PATH] = { 0 };
				if (SHGetFolderPathA(nullptr, CSIDL_MYDOCUMENTS, nullptr, 0, path) == S_OK)
				{
					strcat_s(path, MAX_PATH, "\\My Games\\Skyrim VR\\SKSE\\Weapon Unlocked VR.freezetrace.log");
					fopen_s(&s_traceFile, path, "w");
				}
			}
			return s_traceFile;
		}

		void FreezeTrace(const char* fmt, ...)
		{
			FILE* f = TraceFile();
			if (!f)
			{
				return;
			}
			va_list args;
			va_start(args, fmt);
			vfprintf(f, fmt, args);
			va_end(args);
			fputc('\n', f);
			fflush(f);
		}

		// Arm the per-frame breadcrumbs for ~20s (1200 frames @ 60fps) after an equip.
		void ArmTrace(const char* reason)
		{
			s_traceFramesLeft = 1200;
			FreezeTrace(">>> ARMED (%s)", reason);
		}

		// Frame counter for [equip] trace lines: incremented once per frame in the HIGGS
		// post-VRIK/post-HIGGS callback (after the physics step), so "f<N>" lines from the physics
		// callback, the SKSE task queue and the equip events can be ordered against each other.
		unsigned long long s_equipFrame = 0;

		// [Diagnostics] EquipTrace = 1: one line per step of the shield -> main-hand chain, written to
		// the main log (flushed per line by Log) and, while the freeze tracer is armed, also to the
		// freezetrace file so it interleaves with the per-tick breadcrumbs.
		void EquipTrace(const char* fmt, ...)
		{
			if (!equipTrace)
			{
				return;
			}
			char body[1024];
			va_list args;
			va_start(args, fmt);
			_vsnprintf_s(body, sizeof(body), _TRUNCATE, fmt, args);
			va_end(args);

			Log(LOGLEVEL_ERR, "Weapon Unlocked VR: [equip] f%llu t%lu %s", s_equipFrame, GetCurrentThreadId(), body);
			if (s_traceFramesLeft > 0)
			{
				FreezeTrace("[equip] f%llu t%lu %s", s_equipFrame, GetCurrentThreadId(), body);
			}
		}

		spellwheelPluginApi::ISpellWheelInterface001* s_spellwheelInterface = nullptr;

		// Spellwheel "orb" activity / hand-intent tracking. The wheel is opened/aimed with one
		// controller and the selection trigger is pulled with a controller, which is how we know
		// whether the player meant the main hand or the off hand for the equip that follows.
		enum class SpellwheelHandIntent
		{
			None,
			OffHand,   // secondary wheel, or main wheel selected with the off-hand controller
			MainHand   // main wheel selected with the main-hand controller
		};

		SpellwheelHandIntent s_spellwheelHandIntent = SpellwheelHandIntent::None;
		std::chrono::steady_clock::time_point s_spellwheelHandIntentTime{};

		bool s_wasMainWheelOpen = false;
		bool s_wasSecondaryWheelOpen = false;
		bool s_hasSpellwheelActivity = false;
		std::chrono::steady_clock::time_point s_spellwheelActivityTime{};

		// Inventory/menu equips: while an equip-capable menu (Inventory, Favorites, etc.) is open we
		// track which controller's trigger the player used, so a shield equipped from the menu with
		// the main-hand controller is treated as a main-hand equip (the trigger is often released by
		// the time the equip event fires, so we remember the most recent press over a short window).
		bool s_hasMenuEquipIntent = false;
		bool s_menuEquipIntentIsLeftVR = false;
		std::chrono::steady_clock::time_point s_menuEquipIntentTime{};
		bool s_prevMenuLeftTrigger = false;
		bool s_prevMenuRightTrigger = false;

		bool s_hasShoulderDrawEquipIntent = false;
		bool s_shoulderDrawEquipIntentIsLeftVR = false;
		UInt32 s_shoulderDrawEquipIntentFormId = 0;
		std::chrono::steady_clock::time_point s_shoulderDrawEquipIntentTime{};

		// A main-hand shield equipped from a (paused) menu. The conversion/model-swap pipeline must
		// run on live, unpaused physics frames (the proxy's 3D rebuild + reparent needs them, exactly
		// like the spellwheel path) - running it while the menu is open leaves the proxy invisible. So
		// we queue it here and fire it once the menu closes and the game is unpaused.
		bool s_pendingMenuEquip = false;
		UInt32 s_pendingMenuArmorFormId = 0;
		std::string s_pendingMenuModelPath;
		std::string s_pendingMenuName;

		// After the proxy weapon is equipped its shield mesh attaches to the SHIELD bone (off hand)
		// for a frame or two before we move it. Rather than wait on a fixed timer (which caused a
		// ~1s visible flash in the wrong hand), we poll every physics frame for this short window
		// and re-parent the instant the mesh appears, so the correction is effectively immediate.
		bool s_reparentPending = false;
		UInt32 s_reparentActorFormId = 0;
		std::chrono::steady_clock::time_point s_reparentDeadline{};

		constexpr int kSpellwheelActivityWindowMs = 5000;
		constexpr int kHandIntentWindowMs = 2500;
		constexpr int kMenuEquipIntentMaxAgeMs = 2500;
		constexpr int kShoulderDrawEquipIntentMaxAgeMs = 2500;

		// When a shield is sent to the main hand we cancel it and instead equip this weapon
		// (a "weapon shield" from Weapon Unlocked VR.esp, record 0x04000D62 in the user's load order).
		constexpr const char* kShieldWeaponPlugin = "Weapon Unlocked VR.esp";
		constexpr UInt32 kShieldWeaponBaseFormId = 0x000D62;

		// The shield that the currently-equipped proxy weapon stands in for. While the proxy is in
		// the main hand we take the real shield out of the player's inventory; when the proxy is
		// unequipped we put the shield back and remove the proxy. 0 = no shield is "converted".
		UInt32 s_activeShieldFormId = 0;

		// Form id of the original shield recovered from the SKSE co-save on a hard load (save ->
		// desktop -> reload). Our runtime form mutations (proxy name/model) do NOT persist, so this
		// serialized id is the only reliable way to know which shield to give back when the stray
		// proxy is cleaned up on load. 0 = nothing persisted / already restored.
		UInt32 s_persistedShieldFormId = 0;

		// Counts proxy-weapon unequips that we trigger ourselves (when re-equipping the proxy to
		// rebuild its 3D for a new shield). These must NOT be treated as the player putting the
		// shield away, otherwise we'd restore the shield we're in the middle of swapping in.
		int s_internalProxyUnequipExpected = 0;

		// When the proxy leaves the main hand we don't know immediately whether the player stowed the
		// shield or whether the engine knocked the proxy out as a side effect of equipping a DIFFERENT
		// shield (which happens when a weapon is held in the off hand). We defer the stow a few frames;
		// if a main-hand shield equip (a switch) arrives in that window it cancels the pending stow,
		// so the switch flow runs alone instead of racing a conflicting restore.
		bool s_pendingProxyStow = false;

		// Only ONE shield->proxy conversion may run at a time. Rapidly equipping new shields (cycling
		// through them in the main hand) used to start overlapping conversions whose equip/unequip
		// churn and inventory swaps raced each other - and all clobbered s_activeShieldFormId - which
		// froze the engine. While a conversion is in flight we queue the latest requested shield and
		// run it once the current one finishes (latest-wins; shields superseded while queued are left
		// untouched, which is correct since they never became the active main-hand item).
		bool s_conversionInProgress = false;
		std::chrono::steady_clock::time_point s_conversionStartTime{};

		bool s_pendingShieldEquip = false;
		UInt32 s_pendingShieldFormId = 0;
		std::string s_pendingShieldModel;
		std::string s_pendingShieldName;

		// HIGGS applies weapon-collision havok to the weapon held in each hand every physics step.
		// Our proxy is a WEAPON whose mesh is a shield - feeding that shield geometry to HIGGS weapon
		// collision can send havok into an infinite solve, hard-freezing the game after our hook
		// returns (engine/physics side). While the proxy occupies the main hand we keep HIGGS weapon
		// collision disabled for that hand, and restore it when the proxy is gone.
		bool s_proxyWeaponCollisionDisabled = false;
		bool s_proxyCollisionHandIsLeft = false;

		// HIGGS weapon collision is held OFF during the equip (model swap + reparent are settling),
		// then RE-ENABLED this many frames after the reparent finishes, so the held shield can
		// physically collide/block once everything is stable. Re-armed on every (re)equip. The
		// scene-graph deadlock that previously required keeping collision off for the proxy's whole
		// lifetime was fixed by moving the reparent edits off the physics step; collision can now
		// come back once the mesh has stopped moving.
		// Settle length is [ShieldReparent] CollisionReenableFrames (default 120).
		int s_collisionReenableFramesLeft = 120;
		bool s_collisionReenabledForActiveShield = false;

		// Last thing we observed held in the off hand - either a weapon or a hand spell. Tracked
		// continuously (the off hand is often emptied by the time a main-hand proxy shield finishes
		// converting), so we can report/restore what was most recently there even when the slot is
		// currently empty. s_lastOffHandIsSpell selects how it gets re-equipped.
		UInt32 s_lastOffHandWeaponFormId = 0;
		std::string s_lastOffHandWeaponName;
		bool s_lastOffHandIsSpell = false;

		// True when the most recently observed off-hand occupant was one of OUR proxies (a managed 2H
		// weapon proxy, or the proxy shield). Sticky exactly like the cache above, because equipping a
		// shield drops the real shield into the off hand first, which displaces an off-hand 2H proxy
		// BEFORE our handler runs - so by combo-restore time the slot is already empty. We must not
		// re-equip the stale cached one-handed item over a hand a proxy just owned.
		bool s_lastOffHandWasProxy = false;

		// While blocking with a main-hand proxy shield, off-hand spell casting switches to the manual
		// pipeline from the first registered block until the proxy shield leaves.
		bool s_proxyShieldOffManualCastArmed = false;

		// While blocking with a real off-hand shield, main-hand spell casting switches to the manual
		// pipeline from the first registered block until the main-hand spell leaves.
		bool s_inOffHandRealShieldBlockingStance = false;
		int s_offHandRealShieldBlockStanceStableCount = 0;
		bool s_offHandShieldMainManualCastArmed = false;

		// Last thing observed in the main hand: a readied spell or a one-handed weapon.
		UInt32 s_lastMainHandSpellFormId = 0;
		bool s_lastMainHandOccupantIsSpell = false;

		// Mandatory frames to wait after the proxy reports worn before mutating inventory (~1.5s @ 60fps).
		// This was previously a blind fixed delay and worked reliably; gating only on "proxy worn" with a
		// handful of extra frames was far too fast and froze even on the first equip.
		constexpr int kConvertPostSettleFrames = 90;

		void BeginConversion()
		{
			s_conversionInProgress = true;
			s_conversionStartTime = std::chrono::steady_clock::now();
		}

		void EndConversion()
		{
			s_conversionInProgress = false;
		}

		// Papyrus ObjectReference.RemoveItem native (same address used by Fake Edge VR / WeaponThrowVR).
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

		// Actor::AddSpell / Actor::RemoveSpell (SkyrimVR 1.4.15 offsets, address-library ids
		// 37771 / 37772). An apparel (constant-effect) enchantment can't be carried functionally
		// by a weapon form, so instead we mirror the shield's enchantment as a constant-effect
		// ability and grant it to the player while the proxy weapon shield is equipped.
		typedef bool(*_Actor_AddSpell)(Actor* actor, SpellItem* spell);
		RelocAddr<_Actor_AddSpell> Actor_AddSpell(0x00638430);
		typedef bool(*_Actor_RemoveSpell)(Actor* actor, SpellItem* spell);
		RelocAddr<_Actor_RemoveSpell> Actor_RemoveSpell(0x006385F0);

		// Ability spells that mirror a shield's enchantment + armor. The game dispels active effects
		// ASYNCHRONOUSLY, so we must NOT free/mutate a spell (or its EffectItems) the same instant we
		// RemoveSpell it - a still-live ActiveEffect would dereference freed memory and crash in the
		// active-effect update loop. To stay safe under rapid shield switching we round-robin a small
		// pool of spells: a slot is only rebuilt/freed when we cycle back to it many switches later,
		// by which point its previous active effect is long gone.
		constexpr int kProxySpellPoolSize = 16;
		SpellItem* s_proxySpellPool[kProxySpellPoolSize] = {};
		int s_proxySpellPoolIndex = 0;
		SpellItem* s_appliedProxySpell = nullptr;

		// A runtime-created "Value Modifier" magic effect on the DamageResist actor value (the same
		// mechanism vanilla flesh / fortify-armor effects use). We feed the shield's armor rating in
		// as the effect magnitude so the proxy weapon shield grants armor like the real shield.
		EffectSetting* s_armorEffectSetting = nullptr;

		void AddItemToInventory(TESObjectREFR* target, TESForm* item, SInt32 count, bool silent)
		{
			if (!target || !item)
			{
				return;
			}
			VMClassRegistry* registry = (*g_skyrimVM) ? (*g_skyrimVM)->GetClassRegistry() : nullptr;
			AddItem_Native(registry, 0, target, item, count, silent);
		}

		UInt32 GetProxyWeaponFormId()
		{
			static UInt32 s_cached = 0;
			if (s_cached != 0)
			{
				return s_cached;
			}
			s_cached = GetFullFormIdFromEspAndFormId(kShieldWeaponPlugin, GetBaseFormID(kShieldWeaponBaseFormId));
			return s_cached;
		}

		// Returns true if the given form is currently worn (in either worn extra list) on the actor.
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

		// Returns true if the actor currently carries at least one of the given form.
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


		// Defined below; performs the deferred shield inventory swap on a settled game-thread frame.
		void ScheduleConvertShieldInventory(UInt32 actorFormId, UInt32 restoreFormId, UInt32 removeFormId);

		bool IsLeftHandedMode()
		{
			return leftHandedMode != 0;
		}

		// In Skyrim VR the "main hand" is the right game-hand normally, or the left game-hand
		// when left-handed mode is enabled.
		bool IsMainHandLeftGameHand()
		{
			return IsLeftHandedMode();
		}

		bool VRControllerToGameHand(bool isLeftVRController)
		{
			if (IsLeftHandedMode())
			{
				return !isLeftVRController;
			}

			return isLeftVRController;
		}

		bool GameHandToVRController(bool isLeftGameHand)
		{
			if (IsLeftHandedMode())
			{
				return !isLeftGameHand;
			}

			return isLeftGameHand;
		}

		bool IsOffHandVRController(bool isLeftVRController)
		{
			// Off hand game-hand is the opposite of the main hand game-hand.
			return VRControllerToGameHand(isLeftVRController) != IsMainHandLeftGameHand();
		}

		// True when the off-hand slot currently holds one of OUR proxies - the proxy shield or a
		// managed 2H weapon proxy (greatsword/warhammer/battleaxe). The shield/off-hand combo logic
		// must not re-equip the cached one-handed weapon/spell over a hand a proxy already owns.
		bool IsOffHandOccupiedByProxy()
		{
			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return false;
			}

			const bool offHandIsLeftSlot = !IsMainHandLeftGameHand();
			TESForm* offHandForm = player->GetEquippedObject(offHandIsLeftSlot);
			if (!offHandForm)
			{
				return false;
			}

			const UInt32 fid = offHandForm->formID;
			return fid == GetProxyWeaponFormId() || IsManaged2HProxyForm(fid);
		}

		bool GetControllerTrigger(bool isLeftVRController, bool& outTrigger)
		{
			outTrigger = false;

			// Read the cached state the game itself polled (ControllerStateCache). Never call
			// GetControllerState directly: it re-enters SkyUI-VR's hook -> Scaleform crash.
			vr_1_0_12::VRControllerState_t state{};
			if (!GetCachedControllerState(isLeftVRController, state))
			{
				return false;
			}

			const uint64_t triggerMask = 1ull << vr_1_0_12::k_EButton_SteamVR_Trigger;
			outTrigger = (state.ulButtonPressed & triggerMask) != 0 || state.rAxis[1].x > 0.5f;
			return true;
		}

		// Reads whether a controller currently has any "select/equip" input active - trigger (button
		// or analog pull), face buttons (A / application menu), grip, or the touchpad/stick click.
		// Used for inventory-menu equips, where the confirming button may not be the trigger and
		// where the menu pauses the game (so our per-frame physics-step poll does not run).
		bool GetControllerEquipButtonDown(bool isLeftVRController, bool& outDown)
		{
			outDown = false;

			// Read the cached state the game itself polled (ControllerStateCache). Never call
			// GetControllerState directly: it re-enters SkyUI-VR's hook -> Scaleform crash.
			vr_1_0_12::VRControllerState_t state{};
			if (!GetCachedControllerState(isLeftVRController, state))
			{
				return false;
			}

			const uint64_t equipMask =
				(1ull << vr_1_0_12::k_EButton_SteamVR_Trigger) |
				(1ull << vr_1_0_12::k_EButton_SteamVR_Touchpad) |
				(1ull << vr_1_0_12::k_EButton_A) |
				(1ull << vr_1_0_12::k_EButton_ApplicationMenu) |
				(1ull << vr_1_0_12::k_EButton_Grip);

			outDown = (state.ulButtonPressed & equipMask) != 0 || state.rAxis[1].x > 0.5f;
			return true;
		}

		// At equip-event time, read which VR controller is actively selecting (trigger, grip, etc.).
		// Used when spellwheel or inventory menu intent was recorded on the wrong hand (e.g. stale
		// off-hand wheel intent while the player confirms with the main-hand controller).
		bool TryGetLiveVRControllerHand(bool& outIntendedMainHand)
		{
			bool leftDown = false;
			bool rightDown = false;
			GetControllerEquipButtonDown(true, leftDown);
			GetControllerEquipButtonDown(false, rightDown);

			if (leftDown != rightDown)
			{
				outIntendedMainHand = !IsOffHandVRController(leftDown);
				return true;
			}

			bool leftTrigger = false;
			bool rightTrigger = false;
			GetControllerTrigger(true, leftTrigger);
			GetControllerTrigger(false, rightTrigger);

			if (leftTrigger != rightTrigger)
			{
				outIntendedMainHand = !IsOffHandVRController(leftTrigger);
				return true;
			}

			return false;
		}

		void MarkSpellwheelActivity()
		{
			s_hasSpellwheelActivity = true;
			s_spellwheelActivityTime = std::chrono::steady_clock::now();
		}

		bool IsSpellwheelOpenNow()
		{
			if (!s_spellwheelInterface)
			{
				return false;
			}

			return s_spellwheelInterface->IsMainWheelOpen() || s_spellwheelInterface->IsSecondaryWheelOpen();
		}

		bool HasRecentSpellwheelActivity()
		{
			if (IsSpellwheelOpenNow())
			{
				return true;
			}

			if (!s_hasSpellwheelActivity)
			{
				return false;
			}

			const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - s_spellwheelActivityTime).count();

			if (ageMs > kSpellwheelActivityWindowMs)
			{
				s_hasSpellwheelActivity = false;
				return false;
			}

			return true;
		}

		void MarkSpellwheelHandIntent(SpellwheelHandIntent intent)
		{
			s_spellwheelHandIntent = intent;
			s_spellwheelHandIntentTime = std::chrono::steady_clock::now();
		}

		void ClearSpellwheelHandIntent()
		{
			s_spellwheelHandIntent = SpellwheelHandIntent::None;
		}

		bool HasFreshSpellwheelHandIntent(SpellwheelHandIntent intent)
		{
			if (s_spellwheelHandIntent != intent)
			{
				return false;
			}

			if (!HasRecentSpellwheelActivity())
			{
				ClearSpellwheelHandIntent();
				return false;
			}

			const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - s_spellwheelHandIntentTime).count();

			if (ageMs > kHandIntentWindowMs)
			{
				ClearSpellwheelHandIntent();
				return false;
			}

			return true;
		}

		// True if a menu the player can equip a shield from is currently open (Inventory, Favorites,
		// the VR tween/quick menus, container/barter/gift, or the magic menu).
		bool IsEquipMenuOpen()
		{
			MenuManager* mm = MenuManager::GetSingleton();
			UIStringHolder* strings = UIStringHolder::GetSingleton();
			if (!mm || !strings)
			{
				return false;
			}

			return mm->IsMenuOpen(&strings->inventoryMenu)
				|| mm->IsMenuOpen(&strings->favoritesMenu)
				|| mm->IsMenuOpen(&strings->tweenMenu)
				|| mm->IsMenuOpen(&strings->containerMenu)
				|| mm->IsMenuOpen(&strings->barterMenu)
				|| mm->IsMenuOpen(&strings->giftMenu);
		}

		void ClearMenuEquipIntent()
		{
			s_hasMenuEquipIntent = false;
		}

		// Polled every frame: while an equip menu is open, remember which controller's trigger the
		// player pulled (rising edge, single hand only) so a subsequent equip event can be attributed
		// to that hand even if the trigger has since been released.
		void UpdateMenuEquipTracking()
		{
			if (!IsEquipMenuOpen())
			{
				s_prevMenuLeftTrigger = false;
				s_prevMenuRightTrigger = false;
				return;
			}

			bool leftTrigger = false;
			bool rightTrigger = false;
			GetControllerTrigger(true, leftTrigger);
			GetControllerTrigger(false, rightTrigger);

			const bool leftEdge = leftTrigger && !s_prevMenuLeftTrigger;
			const bool rightEdge = rightTrigger && !s_prevMenuRightTrigger;

			// Only attribute when exactly one trigger newly pressed, so two-handed fumbles are ignored.
			if (leftEdge && !rightTrigger)
			{
				s_hasMenuEquipIntent = true;
				s_menuEquipIntentIsLeftVR = true;
				s_menuEquipIntentTime = std::chrono::steady_clock::now();
			}
			else if (rightEdge && !leftTrigger)
			{
				s_hasMenuEquipIntent = true;
				s_menuEquipIntentIsLeftVR = false;
				s_menuEquipIntentTime = std::chrono::steady_clock::now();
			}

			s_prevMenuLeftTrigger = leftTrigger;
			s_prevMenuRightTrigger = rightTrigger;
		}

		// Returns true and fills outIsLeftVR when there is a recent menu-equip trigger press to
		// attribute the equip to. Consumes the intent.
		bool TryGetMenuEquipIntentVRLeft(bool& outIsLeftVR)
		{
			if (!s_hasMenuEquipIntent)
			{
				return false;
			}

			const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - s_menuEquipIntentTime).count();

			if (ageMs > kMenuEquipIntentMaxAgeMs)
			{
				ClearMenuEquipIntent();
				return false;
			}

			outIsLeftVR = s_menuEquipIntentIsLeftVR;
			ClearMenuEquipIntent();
			return true;
		}

		void ClearShoulderDrawEquipIntent()
		{
			s_hasShoulderDrawEquipIntent = false;
			s_shoulderDrawEquipIntentFormId = 0;
		}

		// Returns true when a shoulder holster draw just queued an equip. Consumes the intent.
		bool TryGetShoulderDrawEquipIntentVRLeft(bool& outIsLeftVR, UInt32 equippedFormId)
		{
			if (!s_hasShoulderDrawEquipIntent)
			{
				return false;
			}

			if (equippedFormId != 0 && s_shoulderDrawEquipIntentFormId != equippedFormId)
			{
				return false;
			}

			const auto ageMs = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - s_shoulderDrawEquipIntentTime).count();

			if (ageMs > kShoulderDrawEquipIntentMaxAgeMs)
			{
				ClearShoulderDrawEquipIntent();
				return false;
			}

			outIsLeftVR = s_shoulderDrawEquipIntentIsLeftVR;
			ClearShoulderDrawEquipIntent();
			return true;
		}

		bool IsShield(TESForm* form)
		{
			if (!form || form->formType != kFormType_Armor)
			{
				return false;
			}

			TESObjectARMO* armor = DYNAMIC_CAST(form, TESForm, TESObjectARMO);
			if (!armor)
			{
				return false;
			}

			return (armor->bipedObject.data.parts & BGSBipedObjectForm::kPart_Shield) != 0;
		}

		// Lowercased model basenames used to identify which child of the SHIELD bone is the shield mesh
		// (to move to WEAPON) vs the off-hand 2H weapon mesh (to leave alone). Pointer/position checks
		// proved unreliable (the meshes aren't visible to a single-frame snapshot), so we match by name.
		std::string s_activeShieldModelBasename;
		std::string s_offHand2HModelBasename;

		// Lowercases an ASCII string.
		std::string ToLowerStr(const char* s)
		{
			std::string out;
			if (s)
			{
				out = s;
				for (char& c : out)
				{
					if (c >= 'A' && c <= 'Z')
					{
						c = static_cast<char>(c - 'A' + 'a');
					}
				}
			}
			return out;
		}

		// Extracts the lowercased filename WITHOUT extension from a model path, e.g.
		// "Weapons\\Steel\\SteelWarhammer.nif" -> "steelwarhammer".
		std::string ModelBasenameLower(const std::string& path)
		{
			if (path.empty())
			{
				return std::string();
			}
			size_t slash = path.find_last_of("\\/");
			size_t start = (slash == std::string::npos) ? 0 : slash + 1;
			size_t dot = path.find_last_of('.');
			size_t end = (dot == std::string::npos || dot < start) ? path.size() : dot;
			return ToLowerStr(path.substr(start, end - start).c_str());
		}

		// True if node 'name' (case-insensitive) contains 'needleLower' anywhere.
		bool NameContainsCI(const char* name, const std::string& needleLower)
		{
			if (!name || needleLower.empty())
			{
				return false;
			}
			return ToLowerStr(name).find(needleLower) != std::string::npos;
		}

		// Recursively searches a subtree for any descendant node whose name contains needleLower.
		bool SubtreeNameContainsCI(NiAVObject* node, const std::string& needleLower, int maxDepth)
		{
			if (!node || maxDepth < 0)
			{
				return false;
			}
			if (NameContainsCI(node->m_name, needleLower))
			{
				return true;
			}
			NiNode* n = node->GetAsNiNode();
			if (n)
			{
				for (UInt16 i = 0; i < n->m_children.m_emptyRunStart; ++i)
				{
					if (SubtreeNameContainsCI(n->m_children.m_data[i], needleLower, maxDepth - 1))
					{
						return true;
					}
				}
			}
			return false;
		}

		// Picks the rendered mesh path for a shield: prefer the armor addon meshes (what is actually
		// drawn), falling back to the biped world model. Mirrors WeaponThrowVR's model selection.
		std::string GetShieldModelPath(TESObjectARMO* armor)
		{
			if (!armor)
			{
				return std::string();
			}

			for (UInt32 i = 0; i < armor->armorAddons.count; ++i)
			{
				TESObjectARMA* arma = nullptr;
				if (!armor->armorAddons.GetNthItem(i, arma) || !arma)
				{
					continue;
				}

				const char* candidates[4] = {
					arma->models[0][0].GetModelName(),
					arma->models[1][0].GetModelName(),
					arma->models[0][1].GetModelName(),
					arma->models[1][1].GetModelName()
				};

				for (const char* candidate : candidates)
				{
					if (candidate && candidate[0] != '\0')
					{
						return std::string(candidate);
					}
				}
			}

			const char* worldMale = armor->bipedModel.textureSwap[0].GetModelName();
			if (worldMale && worldMale[0] != '\0')
			{
				return std::string(worldMale);
			}

			const char* worldFemale = armor->bipedModel.textureSwap[1].GetModelName();
			if (worldFemale && worldFemale[0] != '\0')
			{
				return std::string(worldFemale);
			}

			return std::string();
		}

		// Applies the shield mesh to the proxy weapon. A weapon actually has TWO models: the
		// world / 3rd-person model (weapon->texSwap) and the "1st Person Model Object" which is a
		// separate STAT form (weapon->model) with its own model. In Skyrim VR the weapon you see in
		// your hand is rendered from the 1st-person STAT model, so changing only texSwap never
		// updated the visible mesh. We set both so it looks right from every viewpoint.
		//
		// Called twice per conversion (frame A in PrepareAndEquip, frame B in EquipProxyWeaponTask),
		// both on the game thread. It is now idempotent - SetModelName is skipped when the form already
		// carries this path, so the second call never swaps the model string again while the engine may
		// be loading/attaching the proxy 3D - and guarded against re-entry.
		bool s_applyingShieldModel = false;

		bool ModelPathEquals(const char* current, const std::string& wanted)
		{
			return current && _stricmp(current, wanted.c_str()) == 0;
		}

		void ApplyShieldModelToProxyWeapon(TESObjectWEAP* weapon, const std::string& shieldModelPath, const std::string& shieldName)
		{
			if (!weapon)
			{
				return;
			}
			if (s_applyingShieldModel)
			{
				EquipTrace("ApplyShieldModel SKIPPED (re-entrant call while already applying)");
				return;
			}
			s_applyingShieldModel = true;

			if (diagSkipShieldModelSwap)
			{
				FreezeTrace("[gt] ApplyShieldModel SKIPPED (diag SkipShieldModelSwap=1)");
				LOG_INFO("Weapon Unlocked VR: [diag] SkipShieldModelSwap=1 - proxy keeps native mesh (no shield NIF applied)");
				EquipTrace("ApplyShieldModel skipped (SkipShieldModelSwap=1)");
			}
			else if (!shieldModelPath.empty())
			{
				// Remember the basename so the reparent can identify this shield's mesh by name when it
				// shares the SHIELD bone with an off-hand 2H weapon mesh.
				s_activeShieldModelBasename = ModelBasenameLower(shieldModelPath);

				const bool worldSame = ModelPathEquals(weapon->texSwap.GetModelName(), shieldModelPath);
				const bool firstPersonSame = !weapon->model || ModelPathEquals(weapon->model->texSwap.GetModelName(), shieldModelPath);
				if (worldSame && firstPersonSame)
				{
					EquipTrace("ApplyShieldModel: model already '%s' - no change (weapon=%p)", shieldModelPath.c_str(), (void*)weapon);
				}
				else
				{
					EquipTrace("ApplyShieldModel: SetModelName '%s' (weapon=%p worldSame=%d 1stSame=%d)",
						shieldModelPath.c_str(), (void*)weapon, worldSame ? 1 : 0, firstPersonSame ? 1 : 0);
					FreezeTrace("[gt] ApplyShieldModel SetModelName before (%s)", shieldModelPath.c_str());
					if (!worldSame)
					{
						weapon->texSwap.SetModelName(shieldModelPath.c_str());
					}
					if (weapon->model && !firstPersonSame)
					{
						weapon->model->texSwap.SetModelName(shieldModelPath.c_str());
					}
					FreezeTrace("[gt] ApplyShieldModel SetModelName after");
				}
			}

			// Make the proxy weapon display the real shield's name (inventory tooltip, etc.).
			if (!shieldName.empty())
			{
				weapon->fullName.name = BSFixedString(shieldName.c_str());
			}

			s_applyingShieldModel = false;
		}

		// Per-instance shield metadata we carry across to the proxy weapon so it behaves like the
		// real shield: tempering/durability (health), enchantment + its max charge, and current
		// charge. Base-form (pre-enchanted) shields expose the enchant on the form; player-enchanted
		// shields expose it as ExtraEnchantment on the worn extra list.
		struct ShieldProxyMeta
		{
			bool hasHealth = false;
			float health = 0.0f;
			EnchantmentItem* enchant = nullptr;
			UInt16 maxCharge = 0;
			bool hasCharge = false;
			float charge = 0.0f;
			float armorRating = 0.0f;
			UInt16 proxyDamage = 0;

			bool Any() const { return hasHealth || enchant != nullptr || hasCharge || armorRating > 0.0f; }
		};

		// Maps a shield's armor-material keyword to the damage value the proxy weapon shield should
		// carry, so a higher-tier shield "bashes" for more. Matching is done on the keyword's editor
		// id (e.g. "ArmorMaterialEbony") so it is robust across DLC and load order. Most-specific
		// materials are listed first so e.g. Banded Iron beats plain Iron. Returns 0 when the
		// material is unrecognised, in which case the proxy keeps its default damage record.
		UInt16 GetShieldProxyDamageFromMaterial(TESObjectARMO* armor)
		{
			if (!armor)
			{
				return 0;
			}

			// needle -> INI-tunable damage value (read live so config changes apply on reload).
			struct Entry { const char* needle; const int* damage; };
			const Entry kTable[] = {
				{ "ironbanded",   &proxyDamageBandedIron },
				{ "imperiallight", &proxyDamageImperialLight },
				{ "imperialheavy", &proxyDamageImperial },
				{ "imperial",      &proxyDamageImperial },
				{ "dragonscale",  &proxyDamageDragonscale },
				{ "dragonplate",  &proxyDamageDragonplate },
				{ "stalhrim",     &proxyDamageStalhrim },
				{ "bonemold",     &proxyDamageBonemold },
				{ "chitin",       &proxyDamageChitin },
				{ "falmer",       &proxyDamageFalmer },
				{ "iron",         &proxyDamageIron },
				{ "steel",        &proxyDamageSteel },
				{ "dwarven",      &proxyDamageDwarven },
				{ "elven",        &proxyDamageElven },
				{ "orcish",       &proxyDamageOrcish },
				{ "glass",        &proxyDamageGlass },
				{ "ebony",        &proxyDamageEbony },
				{ "daedric",      &proxyDamageDaedric },
				{ "hide",         &proxyDamageHide },
			};

			const BGSKeywordForm& kf = armor->keyword;
			for (UInt32 i = 0; i < kf.numKeywords; ++i)
			{
				BGSKeyword* kw = kf.keywords ? kf.keywords[i] : nullptr;
				if (!kw)
				{
					continue;
				}
				const char* nameRaw = kw->keyword.c_str();
				if (!nameRaw || !nameRaw[0])
				{
					continue;
				}
				std::string name(nameRaw);
				std::transform(name.begin(), name.end(), name.begin(),
					[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				for (const Entry& e : kTable)
				{
					if (name.find(e.needle) != std::string::npos)
					{
						const int dmg = *e.damage;
						return dmg > 0 ? static_cast<UInt16>(dmg) : 0;
					}
				}
			}
			return 0;
		}

		ShieldProxyMeta CaptureShieldMeta(TESObjectARMO* armor, BaseExtraList* wornList)
		{
			ShieldProxyMeta meta;

			// Base armor rating of the shield (the form stores it x100). The proxy weapon has no
			// armor value, so we re-grant this as a DamageResist buff while it is equipped.
			if (armor)
			{
				meta.armorRating = static_cast<float>(armor->armorValTimes100) / 100.0f;
				meta.proxyDamage = GetShieldProxyDamageFromMaterial(armor);
			}

			if (wornList)
			{
				if (ExtraHealth* h = static_cast<ExtraHealth*>(wornList->GetByType(kExtraData_Health)))
				{
					meta.hasHealth = true;
					meta.health = h->health;
				}
				if (ExtraEnchantment* e = static_cast<ExtraEnchantment*>(wornList->GetByType(kExtraData_Enchantment)))
				{
					meta.enchant = e->enchant;
					meta.maxCharge = e->maxCharge;
				}
				if (ExtraCharge* c = static_cast<ExtraCharge*>(wornList->GetByType(kExtraData_Charge)))
				{
					meta.hasCharge = true;
					meta.charge = c->charge;
				}
			}

			// Pre-enchanted shields keep their enchantment on the base form instead of extra data.
			if (!meta.enchant && armor && armor->enchantable.enchantment)
			{
				meta.enchant = armor->enchantable.enchantment;
				meta.maxCharge = armor->enchantable.maxCharge;
			}

			return meta;
		}

		// Frees the EffectItems we previously allocated onto a pooled spell and empties its list.
		// Only call this when the spell is NOT applied and its active effects are long gone (i.e. on
		// pool-slot reuse), never right after RemoveSpell.
		void FreeSpellEffectItems(SpellItem* spell)
		{
			if (!spell)
			{
				return;
			}
			for (UInt32 i = 0; i < spell->effectItemList.count; ++i)
			{
				MagicItem::EffectItem* item = nullptr;
				if (spell->effectItemList.GetNthItem(i, item) && item)
				{
					delete item;
				}
			}
			spell->effectItemList.Clear();
		}

		// Acquires the next spell from the round-robin pool, creating it on first use. When a slot is
		// reused (kProxySpellPoolSize switches later) its old EffectItems are freed - safe by then,
		// since its active effect was removed many switches ago.
		SpellItem* AcquirePooledProxySpell()
		{
			SpellItem*& slot = s_proxySpellPool[s_proxySpellPoolIndex];
			s_proxySpellPoolIndex = (s_proxySpellPoolIndex + 1) % kProxySpellPoolSize;

			if (!slot)
			{
				IFormFactory* factory = IFormFactory::GetFactoryForType(SpellItem::kTypeID);
				TESForm* form = factory ? factory->Create() : nullptr;
				slot = form ? DYNAMIC_CAST(form, TESForm, SpellItem) : nullptr;
			}
			else
			{
				FreeSpellEffectItems(slot);
			}
			return slot;
		}

		// Lazily creates the constant-effect "fortify armor" magic effect (Value Modifier on the
		// DamageResist actor value). The magnitude is supplied per-equip via the EffectItem, so this
		// single effect can represent any shield's armor rating.
		EffectSetting* GetOrCreateArmorEffectSetting()
		{
			if (s_armorEffectSetting)
			{
				return s_armorEffectSetting;
			}
			IFormFactory* factory = IFormFactory::GetFactoryForType(EffectSetting::kTypeID);
			TESForm* form = factory ? factory->Create() : nullptr;
			s_armorEffectSetting = form ? DYNAMIC_CAST(form, TESForm, EffectSetting) : nullptr;
			if (!s_armorEffectSetting)
			{
				return nullptr;
			}

			EffectSetting::Properties& p = s_armorEffectSetting->properties;
			p.archetype = EffectSetting::Properties::kArchetype_ValueMod;
			p.primaryValue = EffectSetting::Properties::kDamageResist;
			p.castType = EffectSetting::Properties::kCastingType_ConstantEffect;
			p.deliveryType = EffectSetting::Properties::kDeliveryType_Self;
			// Beneficial buff: "Recover" so the armor is taken back when the effect is removed; no
			// hit FX/events and hidden from the active-effect UI to keep it invisible.
			p.flags = EffectSetting::Properties::kEffectType_Recover
				| EffectSetting::Properties::kEffectType_NoHitEffect
				| EffectSetting::Properties::kEffectType_NoHitEvent
				| EffectSetting::Properties::kEffectType_HideInUI;
			p.baseCost = 0.0f;
			s_armorEffectSetting->fullName.name = BSFixedString("Shield Armor");
			return s_armorEffectSetting;
		}

		// Removes our currently-applied proxy ability from the player. Crucially we do NOT free the
		// spell's EffectItems here - the engine dispels the active effect over the next update(s), so
		// the memory must stay valid. It is freed later when the pool slot is reused.
		void RemoveProxyEnchantSpellFromPlayer()
		{
			if (!s_appliedProxySpell)
			{
				return;
			}
			PlayerCharacter* player = *g_thePlayer;
			if (player)
			{
				Actor_RemoveSpell(player, s_appliedProxySpell);
				LOG_INFO("Weapon Unlocked VR: [inv] removed proxy enchant ability from player");
			}
			s_appliedProxySpell = nullptr;
		}

		// Builds a constant-effect, self-targeted ability that mirrors the shield's enchantment AND
		// its armor rating, and grants it to the player, so both are functional while the proxy
		// weapon shield is equipped. Removing the spell (on unequip) cleanly removes them again.
		void ApplyProxyShieldAbilityToPlayer(EnchantmentItem* enchant, float armorRating, const std::string& shieldName)
		{
			// Always clear any previous grant first so swapping shields never stacks abilities.
			RemoveProxyEnchantSpellFromPlayer();

			const bool haveEnchant = enchant && enchant->effectItemList.count > 0;
			const bool haveArmor = armorRating > 0.0f;
			if (!haveEnchant && !haveArmor)
			{
				return;
			}

			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			// Use a fresh pooled spell each time (its EffectItems are built below). Never reuse the
			// just-removed spell, so the engine's pending dispel of the previous ability can finish
			// against still-valid memory.
			SpellItem* spell = AcquirePooledProxySpell();
			if (!spell)
			{
				LOG_INFO("Weapon Unlocked VR: [inv] could not create proxy enchant spell form");
				return;
			}

			// Mirror each of the enchantment's effects onto the ability (sharing the underlying
			// EffectSetting / condition pointers, which we never own or free).
			if (haveEnchant)
			{
				for (UInt32 i = 0; i < enchant->effectItemList.count; ++i)
				{
					MagicItem::EffectItem* src = nullptr;
					if (!enchant->effectItemList.GetNthItem(i, src) || !src)
					{
						continue;
					}
					MagicItem::EffectItem* dst = new MagicItem::EffectItem();
					dst->magnitude = src->magnitude;
					dst->area = src->area;
					dst->duration = src->duration;
					dst->mgef = src->mgef;
					dst->cost = src->cost;
					dst->unk20 = src->unk20;
					spell->effectItemList.Push(dst);
				}
			}

			// Add the armor-rating effect (DamageResist value modifier) so the shield still protects
			// the player even though the proxy is a weapon with no armor value.
			if (haveArmor)
			{
				if (EffectSetting* armorEffect = GetOrCreateArmorEffectSetting())
				{
					MagicItem::EffectItem* dst = new MagicItem::EffectItem();
					dst->magnitude = armorRating;
					dst->area = 0;
					dst->duration = 0;
					dst->mgef = armorEffect;
					dst->cost = 0.0f;
					dst->unk20 = nullptr;
					spell->effectItemList.Push(dst);
				}
			}

			if (spell->effectItemList.count == 0)
			{
				return;
			}

			// Constant-effect, self-targeted ability so the effects apply passively and persist
			// until we remove the spell.
			spell->data.spellType = SpellItem::SpellType::kAbility;
			spell->data.castingType = SpellItem::CastingType::kConstantEffect;
			spell->data.delivery = SpellItem::Delivery::kSelf;
			spell->data.flags = SpellItem::SpellFlag::kNone;
			spell->data.costOverride = 0;
			spell->data.chargeTime = 0.0f;
			spell->data.castDuration = 0.0f;
			spell->data.range = 0.0f;
			spell->data.castingPerk = nullptr;
			spell->hostile = haveEnchant ? enchant->hostile : 0;
			if (!shieldName.empty())
			{
				spell->fullName.name = BSFixedString(shieldName.c_str());
			}

			Actor_AddSpell(player, spell);
			s_appliedProxySpell = spell;
			LOG_INFO("Weapon Unlocked VR: [inv] applied proxy shield ability (%u effects, enchant %08X, armor %.0f) to player",
				spell->effectItemList.count, haveEnchant ? enchant->formID : 0, armorRating);
		}


		// Builds a rotation matrix from XYZ Euler angles in degrees (R = Rz * Ry * Rx).
		NiMatrix33 MakeRotationFromEulerDegrees(float degX, float degY, float degZ)
		{
			const float kDeg2Rad = 3.14159265358979323846f / 180.0f;
			const float rx = degX * kDeg2Rad;
			const float ry = degY * kDeg2Rad;
			const float rz = degZ * kDeg2Rad;

			const float cx = std::cos(rx), sx = std::sin(rx);
			const float cy = std::cos(ry), sy = std::sin(ry);
			const float cz = std::cos(rz), sz = std::sin(rz);

			NiMatrix33 m;
			m.data[0][0] = cy * cz;
			m.data[0][1] = cz * sx * sy - cx * sz;
			m.data[0][2] = cx * cz * sy + sx * sz;
			m.data[1][0] = cy * sz;
			m.data[1][1] = cx * cz + sx * sy * sz;
			m.data[1][2] = -cz * sx + cx * sy * sz;
			m.data[2][0] = -sy;
			m.data[2][1] = cy * sx;
			m.data[2][2] = cx * cy;
			return m;
		}

		// Returns the first non-null child of a node (the mounted item mesh), or null.
		NiAVObject* FirstChildMesh(NiAVObject* obj)
		{
			if (!obj)
			{
				return nullptr;
			}

			NiNode* node = obj->GetAsNiNode();
			if (!node)
			{
				return nullptr;
			}

			for (UInt16 i = 0; i < node->m_children.m_emptyRunStart; ++i)
			{
				NiAVObject* child = node->m_children.m_data[i];
				if (child)
				{
					return child;
				}
			}
			return nullptr;
		}

		// Recursively finds the first node whose name matches (case-insensitive), depth-limited.
		NiAVObject* FindNodeByNameCI(NiAVObject* root, const char* name, int maxDepth)
		{
			if (!root || maxDepth < 0)
			{
				return nullptr;
			}

			if (root->m_name && _stricmp(root->m_name, name) == 0)
			{
				return root;
			}

			NiNode* node = root->GetAsNiNode();
			if (node)
			{
				for (UInt16 i = 0; i < node->m_children.m_emptyRunStart; ++i)
				{
					NiAVObject* found = FindNodeByNameCI(node->m_children.m_data[i], name, maxDepth - 1);
					if (found)
					{
						return found;
					}
				}
			}
			return nullptr;
		}

		// Applies the INI-tunable corrective transform to a mesh so the armor shield (authored for
		// the shield bone) sits correctly when held as a weapon.
		void OrientShieldMesh(NiAVObject* mesh)
		{
			if (!mesh)
			{
				return;
			}

			mesh->m_localTransform.rot = MakeRotationFromEulerDegrees(shieldModelRotX, shieldModelRotY, shieldModelRotZ);
			mesh->m_localTransform.pos = NiPoint3(shieldModelPosX, shieldModelPosY, shieldModelPosZ);
			mesh->m_localTransform.scale = shieldModelScale;
		}

		// True if 'ancestor' is the same node as, or an ancestor of, 'node' (walking up parents).
		// Used to guarantee we never attach a node beneath one of its own descendants, which would
		// turn the scene graph into a cycle and hard-freeze the engine's traversal.
		bool IsSameOrAncestor(NiAVObject* ancestor, NiAVObject* node)
		{
			if (!ancestor || !node)
			{
				return false;
			}
			for (NiAVObject* cur = node; cur != nullptr; cur = cur->m_parent)
			{
				if (cur == ancestor)
				{
					return true;
				}
			}
			return false;
		}

		// The exact mesh node we moved onto the WEAPON bone, per skeleton, kept alive by NiPointer.
		// On proxy unequip we detach precisely these so a stale shield mesh can't linger on the WEAPON
		// node (its leftover havok collision is a freeze risk). Pointer-tracked so we only ever remove
		// the mesh WE attached - never a real weapon that legitimately lives on the WEAPON node.
		NiPointer<NiAVObject> s_reparentedMesh3rd;
		NiPointer<NiAVObject> s_reparentedMesh1st;
		bool s_detachReparentedMeshesPending = false;

		// Re-seat support (shield main hand + 2H proxy off hand). When an OFF-hand 2H proxy is equipped
		// while a proxy shield is in the main hand, the genuinely two-handed ORIGINAL weapon equip
		// knocks the proxy shield out of the main hand; our stow logic would then put the shield away.
		// Instead we cancel that stow and re-equip the proxy shield to the main hand once the 2H proxy
		// settles in the off hand. During the re-seat the SHIELD bone briefly holds BOTH meshes (the
		// off-hand 2H mesh AND the freshly re-equipped shield mesh); the exclude pointers below tell the
		// reparent which child is the off-hand 2H mesh so it moves ONLY the shield to the WEAPON bone.
		bool s_reseatShieldPending = false;
		bool s_reseatScheduled = false;
		NiPointer<NiAVObject> s_reparentExclude3rd;
		NiPointer<NiAVObject> s_reparentExclude1st;

		// ---- SHIELD -> WEAPON reparent (1.2.1 crash fix) ------------------------------------------
		//
		// Crash (v1.2, 2 of 7 equips): ACCESS_VIOLATION reading [null+0x280] in vanilla code called from
		// HIGGS's PlayerCharacter_Update hook, right after the FIRST ShieldSceneGraphTask run, with our
		// proxy weapon form in R15. On equips that did not crash, the first 1-2 task runs found no mesh
		// yet and the move happened on run 2-3. So the crash happens exactly when the proxy 3D is
		// already on the SHIELD bone the first time we look: we moved it (and cleared "orphans" off
		// WEAPON) in the same frame the engine attached it, before the engine's own post-attach work
		// for that item ran in the player update. The engine then looked the item up again and got null.
		//
		// Rules now enforced every run (ShieldSceneGraphTask, game thread, SKSE task queue):
		//  1. Only act once the proxy is the item equipped in the main hand.
		//  2. Only act while HIGGS weapon collision is OFF for that hand (else turn it off, retry).
		//  3. The proxy mesh must sit unchanged on SHIELD for [ShieldReparent] StableFrames consecutive
		//     runs (identity compared only - never dereferenced from a previous frame).
		//  4. Bones and mesh are re-resolved by name every run and held by NiPointer while we work.
		//  5. Orphan cleanup on WEAPON only removes nodes that are OUR proxy meshes (name carries the
		//     proxy form id); anything else (a real weapon the engine is still unequipping) is left
		//     alone. Removed nodes are kept alive for a while instead of freed on the spot.
		//  6. Anything missing -> abort this run without touching the scene graph, retry next frame.

		struct SkeletonReparentState
		{
			bool done = false;
			uintptr_t candidateId = 0;  // identity of last run's candidate mesh; compared only, never dereferenced
			int stableRuns = 0;
		};
		SkeletonReparentState s_reparentState3rd;
		SkeletonReparentState s_reparentState1st;

		// Nodes we removed from the scene graph (orphans / detached meshes), kept referenced for
		// kRemovedNodeKeepAliveFrames so a raw pointer still held elsewhere can't dangle into freed
		// memory. Pruned on every scene-graph run.
		struct RemovedNode
		{
			NiPointer<NiAVObject> node;
			unsigned long long removedAtFrame;
		};
		std::vector<RemovedNode> s_removedNodes;
		constexpr unsigned long long kRemovedNodeKeepAliveFrames = 600;

		void KeepRemovedNodeAlive(NiAVObject* node)
		{
			if (node)
			{
				RemovedNode r;
				r.node = node;
				r.removedAtFrame = s_equipFrame;
				s_removedNodes.push_back(r);
			}
		}

		void PruneRemovedNodes()
		{
			for (size_t i = 0; i < s_removedNodes.size();)
			{
				if (s_equipFrame - s_removedNodes[i].removedAtFrame >= kRemovedNodeKeepAliveFrames)
				{
					s_removedNodes.erase(s_removedNodes.begin() + i);
				}
				else
				{
					++i;
				}
			}
		}

		// Frames left before ProcessPendingReparentDetach may detach (set on proxy unequip), and the
		// exact meshes to detach, snapshotted when the detach is scheduled. Snapshotting (instead of
		// reading s_reparentedMesh* when the delay ends) means a NEW shield reparented during the delay
		// can never be the one we detach.
		int s_detachDelayRunsLeft = 0;
		NiPointer<NiAVObject> s_pendingDetachMesh3rd;
		NiPointer<NiAVObject> s_pendingDetachMesh1st;

		enum class ReparentStep
		{
			Moved,          // mesh moved SHIELD -> WEAPON this run
			Waiting,        // mesh present but not yet stable - retry next run
			Missing,        // skeleton / bone / mesh not there - retry next run
			Unsafe          // would corrupt the scene graph - retry next run
		};

		const char* ReparentStepName(ReparentStep s)
		{
			switch (s)
			{
			case ReparentStep::Moved: return "MOVED";
			case ReparentStep::Waiting: return "waiting";
			case ReparentStep::Missing: return "missing";
			default: return "unsafe";
			}
		}

		std::string ProxyIdNeedle()
		{
			char buf[16];
			sprintf_s(buf, sizeof(buf), "%08x", GetProxyWeaponFormId());
			return std::string(buf);
		}

		void ResetSkeletonCandidate(SkeletonReparentState& st)
		{
			st.candidateId = 0;
			st.stableRuns = 0;
		}

		// One skeleton, one run. Never touches the scene graph unless every precondition holds.
		ReparentStep StepSkeletonReparent(NiNode* skeletonRoot, SkeletonReparentState& st, NiPointer<NiAVObject>& trackedMesh, NiAVObject* excludeMesh, const char* which)
		{
			if (!skeletonRoot)
			{
				ResetSkeletonCandidate(st);
				EquipTrace("reparent %s: skeleton root missing - retry", which);
				return ReparentStep::Missing;
			}

			// Fresh lookups every run, held by NiPointer for the duration of this run.
			NiPointer<NiAVObject> shieldObj(FindNodeByNameCI(skeletonRoot, "SHIELD", 60));
			NiPointer<NiAVObject> weaponObj(FindNodeByNameCI(skeletonRoot, "WEAPON", 60));
			NiNode* shieldAsNode = shieldObj.m_pObject ? shieldObj.m_pObject->GetAsNiNode() : nullptr;
			NiNode* weaponAsNode = weaponObj.m_pObject ? weaponObj.m_pObject->GetAsNiNode() : nullptr;
			if (!shieldAsNode || !weaponAsNode)
			{
				ResetSkeletonCandidate(st);
				EquipTrace("reparent %s: bone missing (SHIELD=%p WEAPON=%p) - retry", which, (void*)shieldAsNode, (void*)weaponAsNode);
				return ReparentStep::Missing;
			}

			const std::string needle = ProxyIdNeedle();

			// Pick the shield mesh among SHIELD's children. The engine names each held-weapon node
			// "Weapon  (<FormID>)", so the child whose subtree carries the proxy form id is the
			// authoritative match. During a shield(main)+2H(off) re-seat SHIELD also holds the off-hand
			// 2H mesh, which must stay - never fall back to "first child" when there is more than one.
			const UInt16 childCount = shieldAsNode->m_children.m_emptyRunStart;
			const bool ambiguous = childCount > 1;
			NiAVObject* byFormId = nullptr;
			NiAVObject* firstNonExclude = nullptr;
			for (UInt16 i = 0; i < childCount; ++i)
			{
				NiAVObject* child = shieldAsNode->m_children.m_data[i];
				if (!child)
				{
					continue;
				}
				if (ambiguous)
				{
					LOG_INFO("Weapon Unlocked VR: [reparent] SHIELD child[%u] '%s'", i, child->m_name ? child->m_name : "(null)");
				}
				if (!byFormId && SubtreeNameContainsCI(child, needle, 4))
				{
					byFormId = child;
				}
				if (!firstNonExclude && child != excludeMesh)
				{
					firstNonExclude = child;
				}
			}
			NiPointer<NiAVObject> mesh(byFormId ? byFormId : (ambiguous ? nullptr : firstNonExclude));
			NiAVObject* meshRaw = mesh.m_pObject;

			if (!meshRaw)
			{
				ResetSkeletonCandidate(st);
				// Nothing of ours on SHIELD yet. (We deliberately do NOT treat a proxy-named node already on
				// WEAPON as "done": during a shield swap that is the previous shield's orphan, and the new
				// mesh still has to be moved. If nothing ever appears, the window times out as before.)
				EquipTrace("reparent %s: no proxy mesh on SHIELD %p yet (children=%u) - retry", which, (void*)shieldAsNode, childCount);
				return ReparentStep::Missing;
			}

			// Degenerate cases that would corrupt the scene graph (a node nested inside an already-moved
			// mesh matched instead of the real bone). Skip - retry next run.
			if (shieldAsNode == weaponAsNode || meshRaw == weaponObj.m_pObject || IsSameOrAncestor(meshRaw, weaponAsNode))
			{
				ResetSkeletonCandidate(st);
				LOG_INFO("Weapon Unlocked VR: [reparent] SKIPPED unsafe re-parent (would corrupt scene graph)");
				EquipTrace("reparent %s: UNSAFE (SHIELD=%p WEAPON=%p mesh=%p) - retry", which, (void*)shieldAsNode, (void*)weaponAsNode, (void*)meshRaw);
				return ReparentStep::Unsafe;
			}

			// Stability gate: the same mesh must be seen on SHIELD for StableFrames consecutive runs, so
			// we never move it in the frame the engine attached it (before its post-attach work in the
			// player update has run).
			const uintptr_t id = reinterpret_cast<uintptr_t>(meshRaw);
			if (id == st.candidateId)
			{
				++st.stableRuns;
			}
			else
			{
				st.candidateId = id;
				st.stableRuns = 1;
			}
			const int needRuns = shieldReparentStableFrames > 1 ? shieldReparentStableFrames : 1;
			if (st.stableRuns < needRuns)
			{
				EquipTrace("reparent %s: mesh %p on SHIELD %p stable %d/%d - waiting", which, (void*)mesh.m_pObject, (void*)shieldAsNode, st.stableRuns, needRuns);
				return ReparentStep::Waiting;
			}

			// Orphan cleanup: remove only OUR stale proxy meshes from WEAPON (left there by a previous
			// shield - their leftover havok collision was the old "freeze on 2nd shield"). Never remove
			// anything else: a real weapon on WEAPON is one the engine is still unequipping.
			for (int i = static_cast<int>(weaponAsNode->m_children.m_emptyRunStart) - 1; i >= 0; --i)
			{
				NiPointer<NiAVObject> existingHold(weaponAsNode->m_children.m_data[i]);
				NiAVObject* existing = existingHold.m_pObject;
				if (!existing || existing == meshRaw)
				{
					continue;
				}
				if (!SubtreeNameContainsCI(existing, needle, 4))
				{
					EquipTrace("reparent %s: WEAPON child %p '%s' is not ours - left alone", which, (void*)existing,
						existing->m_name ? existing->m_name : "(null)");
					continue;
				}
				EquipTrace("reparent %s: orphan cleanup RemoveChild %p from WEAPON %p", which, (void*)existing, (void*)weaponAsNode);
				FreezeTrace("    [reparent] orphan-cleanup RemoveChild before (existing=%p)", (void*)existing);
				KeepRemovedNodeAlive(existing);
				weaponAsNode->RemoveChild(existing);
				FreezeTrace("    [reparent] orphan-cleanup RemoveChild after");
				LOG_INFO("Weapon Unlocked VR: [reparent] removed stale shield mesh from WEAPON node (orphan cleanup)");
			}

			// Final re-check right before the move.
			if (meshRaw->m_parent != shieldAsNode)
			{
				ResetSkeletonCandidate(st);
				EquipTrace("reparent %s: mesh %p parent changed to %p before move - retry", which, (void*)meshRaw, (void*)meshRaw->m_parent);
				return ReparentStep::Waiting;
			}

			LOG_INFO("Weapon Unlocked VR: [reparent] moving '%s' SHIELD->WEAPON (shieldChildren=%u shieldBasename='%s' 2hBasename='%s')",
				meshRaw->m_name ? meshRaw->m_name : "(null)", childCount,
				s_activeShieldModelBasename.c_str(), s_offHand2HModelBasename.c_str());
			EquipTrace("reparent %s: MOVE mesh %p SHIELD %p -> WEAPON %p (stable %d runs)", which, (void*)meshRaw, (void*)shieldAsNode, (void*)weaponAsNode, st.stableRuns);

			FreezeTrace("    [reparent] SHIELD->WEAPON RemoveChild before (mesh=%p)", (void*)meshRaw);
			shieldAsNode->RemoveChild(meshRaw);   // 'mesh' NiPointer keeps it alive across the move
			FreezeTrace("    [reparent] AttachChild before");
			weaponAsNode->AttachChild(meshRaw, true);
			FreezeTrace("    [reparent] AttachChild after; OrientShieldMesh");
			OrientShieldMesh(meshRaw);
			FreezeTrace("    [reparent] done");
			trackedMesh = meshRaw;
			EquipTrace("reparent %s: move done (mesh parent=%p)", which, (void*)meshRaw->m_parent);
			return ReparentStep::Moved;
		}

		// Detaches the exact meshes we parked on the WEAPON bone (set on proxy unequip). Runs from
		// ShieldSceneGraphTask (game thread), and only after DetachDelayFrames runs so the engine has
		// finished its own unequip of that item first.
		void ProcessPendingReparentDetach()
		{
			if (!s_detachReparentedMeshesPending)
			{
				return;
			}
			if (s_detachDelayRunsLeft > 0)
			{
				EquipTrace("detach: waiting %d more run(s) after proxy unequip", s_detachDelayRunsLeft);
				--s_detachDelayRunsLeft;
				return;
			}
			s_detachReparentedMeshesPending = false;

			auto detach = [](NiPointer<NiAVObject>& tracked, const char* which)
			{
				if (!tracked.m_pObject)
				{
					return;
				}
				NiAVObject* trackedRaw = tracked.m_pObject;
				NiPointer<NiNode> parentHold(trackedRaw->m_parent);
				NiNode* parent = parentHold.m_pObject;
				if (parent)
				{
					EquipTrace("detach %s: RemoveChild mesh %p from %p", which, (void*)trackedRaw, (void*)parent);
					FreezeTrace("    [detach] RemoveChild before (%s, tracked=%p)", which, (void*)trackedRaw);
					KeepRemovedNodeAlive(trackedRaw);
					parent->RemoveChild(trackedRaw);
					FreezeTrace("    [detach] RemoveChild after (%s)", which);
					LOG_INFO("Weapon Unlocked VR: [reparent] detached reparented shield mesh on proxy unequip (%s skeleton)", which);
				}
				else
				{
					EquipTrace("detach %s: mesh %p already has no parent - nothing to do", which, (void*)tracked.m_pObject);
				}
				tracked = nullptr;
			};
			detach(s_pendingDetachMesh3rd, "3rd");
			detach(s_pendingDetachMesh1st, "1st");
		}

		// Starts the re-parent window. Re-reads the INI once here so the orientation transform and
		// the [ShieldReparent] timings can be tuned live (edit ini, re-equip, observe).
		void BeginShieldReparentPolling(UInt32 actorFormId)
		{
			ArmTrace("BeginShieldReparentPolling");
			loadConfig();
			s_reparentActorFormId = actorFormId;
			const int timeoutMs = shieldReparentTimeoutMs > 0 ? shieldReparentTimeoutMs : 2000;
			s_reparentDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
			s_reparentPending = true;
			s_reparentState3rd = SkeletonReparentState{};
			s_reparentState1st = SkeletonReparentState{};

			// Default: no off-hand mesh to skip. The re-seat path sets these AFTER calling this.
			s_reparentExclude3rd = nullptr;
			s_reparentExclude1st = nullptr;

			// Re-arm the HIGGS weapon-collision settle countdown: collision stays off through this
			// (re)equip's model-swap/reparent and comes back CollisionReenableFrames frames after the
			// reparent finishes (or times out).
			s_collisionReenableFramesLeft = shieldCollisionReenableFrames;
			s_collisionReenabledForActiveShield = false;

			EquipTrace("BeginShieldReparentPolling actor=%08X timeout=%dms stableFrames=%d collisionReenableFrames=%d",
				actorFormId, timeoutMs, shieldReparentStableFrames, shieldCollisionReenableFrames);
		}

		// Defined later (after the task classes); schedules a weapon or spell to be equipped to the
		// main or off hand a few frames later.
		void ScheduleEquipWeaponToHand(UInt32 actorFormId, UInt32 formId, bool isSpell, bool toMainHand, int frames);
		bool IsTwoHandedMeleeWeapon(TESForm* form);

		// Runs once per frame from ShieldSceneGraphTask (game thread) while the window is open.
		void PollShieldReparent()
		{
			if (!s_reparentPending)
			{
				return;
			}

			if (std::chrono::steady_clock::now() > s_reparentDeadline)
			{
				EquipTrace("reparent: TIMEOUT - giving up cleanly (3rd done=%d stable=%d, 1st done=%d stable=%d); scene graph left as is",
					s_reparentState3rd.done ? 1 : 0, s_reparentState3rd.stableRuns,
					s_reparentState1st.done ? 1 : 0, s_reparentState1st.stableRuns);
				LOG_INFO("Weapon Unlocked VR: [reparent] window timed out before the shield mesh settled - left unmoved");
				s_reparentPending = false;
				// Re-seat window is over; allow normal stows again.
				s_reseatShieldPending = false;
				return;
			}

			PlayerCharacter* player = *g_thePlayer;
			TESForm* actorForm = LookupFormByID(s_reparentActorFormId);
			Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
			if (!player || !actor || actor != player)
			{
				EquipTrace("reparent: player/actor not available - retry");
				return;
			}

			// Gate 1: the proxy must actually be the main-hand item (equip processed), not just queued.
			const bool mainHandIsLeftGameHand = IsMainHandLeftGameHand();
			TESForm* mainHandForm = player->GetEquippedObject(mainHandIsLeftGameHand);
			if (!mainHandForm || mainHandForm->formID != GetProxyWeaponFormId())
			{
				ResetSkeletonCandidate(s_reparentState3rd);
				ResetSkeletonCandidate(s_reparentState1st);
				EquipTrace("reparent: proxy not equipped in main hand yet (main=%08X) - retry", mainHandForm ? mainHandForm->formID : 0);
				return;
			}

			// Gate 2: HIGGS weapon collision must be OFF for the proxy hand while we edit the mesh. If it
			// isn't, turn it off now and retry next frame so a full physics step runs without it first.
			// Only during a conversion (s_activeShieldFormId set): that is when UpdateProxyWeaponCollision
			// keeps it off every physics step. On the load refresh nothing keeps it off, so forcing it
			// here would just ping-pong with the restore; the old behaviour (no gate) applies there.
			if (higgsInterface && s_activeShieldFormId != 0)
			{
				const bool mainHandVRisLeft = GameHandToVRController(mainHandIsLeftGameHand);
				if (!higgsInterface->IsWeaponCollisionDisabled(mainHandVRisLeft))
				{
					higgsInterface->DisableWeaponCollision(mainHandVRisLeft);
					s_proxyWeaponCollisionDisabled = true;
					s_proxyCollisionHandIsLeft = mainHandVRisLeft;
					ResetSkeletonCandidate(s_reparentState3rd);
					ResetSkeletonCandidate(s_reparentState1st);
					EquipTrace("reparent: HIGGS weapon collision was ON for proxy hand - disabled, retry next frame");
					return;
				}
			}

			// Move once per skeleton, then leave it alone.
			if (!s_reparentState3rd.done)
			{
				const ReparentStep r = StepSkeletonReparent(actor->GetNiNode(), s_reparentState3rd, s_reparentedMesh3rd, s_reparentExclude3rd, "3rd");
				s_reparentState3rd.done = (r == ReparentStep::Moved);
				if (s_reparentState3rd.done)
				{
					EquipTrace("reparent 3rd: %s", ReparentStepName(r));
				}
			}
			if (!s_reparentState1st.done)
			{
				const ReparentStep r = StepSkeletonReparent(player->firstPersonSkeleton, s_reparentState1st, s_reparentedMesh1st, s_reparentExclude1st, "1st");
				s_reparentState1st.done = (r == ReparentStep::Moved);
				if (s_reparentState1st.done)
				{
					EquipTrace("reparent 1st: %s", ReparentStepName(r));
				}
			}

			if (s_reparentState3rd.done && s_reparentState1st.done)
			{
				EquipTrace("reparent: both skeletons done - window closed; collision re-enable countdown starts");
				s_reparentPending = false;

				// Reparent finished; the exclude pointers (off-hand 2H mesh, if any) are no longer needed.
				s_reparentExclude3rd = nullptr;
				s_reparentExclude1st = nullptr;

				// Re-seat fully settled - allow normal stows again.
				s_reseatShieldPending = false;

				// Proxy shield is now fully equipped in the main hand and finished all its model /
				// reparenting cycles. Report the LAST weapon known to have been in the off hand
				// (tracked continuously, since the off hand is usually emptied by this point).
				if (IsOffHandOccupiedByProxy() || s_lastOffHandWasProxy)
				{
					// A proxy owns (or just owned, before the shield displaced it) the off hand - either
					// a managed 2H weapon proxy or the proxy shield. Re-equipping the stale cached
					// one-handed item would clobber it, so skip the combo restore.
					LOG_INFO("Weapon Unlocked VR: [offhand] proxy shield equipped - off hand held a proxy, skipping combo re-equip");
				}
				else if (s_lastOffHandWeaponFormId != 0)
				{
					LOG_INFO("Weapon Unlocked VR: [offhand] proxy shield equipped - last known off-hand %s: \"%s\" (record %08X)",
						s_lastOffHandIsSpell ? "spell" : "weapon",
						!s_lastOffHandWeaponName.empty() ? s_lastOffHandWeaponName.c_str() : "<unnamed>", s_lastOffHandWeaponFormId);

					// Equipping the shield to the main hand knocks the weapon/spell out of the off
					// hand, so re-equip the last-known off-hand item to restore the combo.
					ScheduleEquipWeaponToHand(player->formID, s_lastOffHandWeaponFormId, s_lastOffHandIsSpell, false /*off hand*/, 5);
				}
				else
				{
					LOG_INFO("Weapon Unlocked VR: [offhand] proxy shield equipped - no off-hand weapon/spell seen yet");
				}
			}
		}

		// Frame B: re-applies the shield model and equips the proxy weapon to the main hand. Runs a
		// frame after the proxy weapon was unequipped so the engine genuinely rebuilds the weapon's
		// 3D from the new model path (a same-frame unequip+equip is collapsed and never rebuilt).
		class EquipProxyWeaponTask : public TaskDelegate
		{
		public:
			UInt32 m_actorFormId;
			UInt32 m_weaponFormId;
			std::string m_shieldModelPath;
			std::string m_shieldName;
			ShieldProxyMeta m_meta;

			EquipProxyWeaponTask(UInt32 actorFormId, UInt32 weaponFormId, const std::string& shieldModelPath, const std::string& shieldName, const ShieldProxyMeta& meta)
				: m_actorFormId(actorFormId)
				, m_weaponFormId(weaponFormId)
				, m_shieldModelPath(shieldModelPath)
				, m_shieldName(shieldName)
				, m_meta(meta)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(EquipProxyWeaponTask);
				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				if (!actor)
				{
					return;
				}

				TESForm* weaponForm = LookupFormByID(m_weaponFormId);
				TESObjectWEAP* weapon = weaponForm ? DYNAMIC_CAST(weaponForm, TESForm, TESObjectWEAP) : nullptr;
				if (!weaponForm || !weapon)
				{
					return;
				}

				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!equipMan)
				{
					return;
				}

				// Re-assert the shield model and name right before the (rebuilding) equip.
				ApplyShieldModelToProxyWeapon(weapon, m_shieldModelPath, m_shieldName);

				// A weapon form can't carry an apparel (constant-effect) enchantment functionally, so
				// keep the proxy weapon itself un-enchanted and instead grant the shield's enchantment
				// (and armor rating) to the player as a constant-effect ability. This is removed when
				// the proxy is unequipped, restoring the player to their original state.
				weapon->enchantable.enchantment = nullptr;
				weapon->enchantable.maxCharge = 0;
				ApplyProxyShieldAbilityToPlayer(m_meta.enchant, m_meta.armorRating, m_shieldName);

				// Set the proxy weapon's damage to the per-tier value derived from the real shield's
				// material (INI-tunable). This makes shield bashes scale with the shield's tier.
				if (m_meta.proxyDamage > 0)
				{
					weapon->damage.attackDamage = m_meta.proxyDamage;
					LOG_INFO("[inv] set proxy weapon damage record to %u", m_meta.proxyDamage);
				}

				const bool mainHandIsLeftGameHand = IsMainHandLeftGameHand();
				BGSEquipSlot* mainSlot = mainHandIsLeftGameHand ? GetLeftHandSlot() : GetRightHandSlot();

				// Disable HIGGS weapon collision for the target hand BEFORE the equip, so HIGGS never
				// builds/activates a weapon collidable for the proxy (a shield mesh living in a weapon
				// slot). The per-frame UpdateProxyWeaponCollision only disabled it the frame AFTER the
				// equip - one frame too late - which leaves a window where the first physics step runs
				// with the proxy's collidable live. Suspected cause of the post-equip havok deadlock.
				if (higgsInterface)
				{
					const bool mainHandVRisLeft = GameHandToVRController(mainHandIsLeftGameHand);
					if (!higgsInterface->IsWeaponCollisionDisabled(mainHandVRisLeft))
					{
						higgsInterface->DisableWeaponCollision(mainHandVRisLeft);
					}
					s_proxyWeaponCollisionDisabled = true;
					s_proxyCollisionHandIsLeft = mainHandVRisLeft;
					FreezeTrace("[gt] disabled HIGGS weapon collision (mainHandVRisLeft=%d) BEFORE proxy equip", mainHandVRisLeft ? 1 : 0);
					EquipTrace("collision: HIGGS weapon collision DISABLED (VR %s hand) before proxy equip (now disabled=%d)",
						mainHandVRisLeft ? "LEFT" : "RIGHT", higgsInterface->IsWeaponCollisionDisabled(mainHandVRisLeft) ? 1 : 0);
				}

				FreezeTrace("[gt] EquipProxyWeaponTask EquipItem before (proxy=%08X)", m_weaponFormId);
				EquipTrace("EquipProxyWeaponTask EquipItem before (proxy=%08X slot=%s)", m_weaponFormId, mainHandIsLeftGameHand ? "LEFT" : "RIGHT");
				CALL_MEMBER_FN(equipMan, EquipItem)(actor, weaponForm, nullptr, 1, mainSlot, true, false, false, nullptr);
				FreezeTrace("[gt] EquipProxyWeaponTask EquipItem after");
				{
					TESForm* nowMain = actor->GetEquippedObject(mainHandIsLeftGameHand);
					EquipTrace("EquipProxyWeaponTask EquipItem after (main hand now %08X)", nowMain ? nowMain->formID : 0);
				}

				// The freshly equipped shield mesh attaches to the SHIELD bone (off hand) for a
				// frame or two. Start the per-frame re-parent so it is moved to the WEAPON bone the
				// instant it appears - no visible delay in the wrong hand.
				BeginShieldReparentPolling(m_actorFormId);

			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		// Frame A: makes sure the proxy weapon is in the player's inventory (it is NOT by default),
		// applies the unequipped shield's mesh to the proxy weapon form, and unequips the proxy weapon
		// if it is currently worn. The actual equip is deferred to the next frame (EquipProxyWeaponTask)
		// so the engine rebuilds the weapon's 3D from the new model path instead of reusing the old one.
		void PrepareAndEquipShieldWeaponToMainHand(Actor* actor, const std::string& shieldModelPath, const std::string& shieldName, const ShieldProxyMeta& meta)
		{
			if (!actor)
			{
				return;
			}

			const UInt32 weaponFormId = GetFullFormIdFromEspAndFormId(kShieldWeaponPlugin, GetBaseFormID(kShieldWeaponBaseFormId));
			if (!weaponFormId)
			{
				return;
			}

			TESForm* weaponForm = LookupFormByID(weaponFormId);
			TESObjectWEAP* weapon = weaponForm ? DYNAMIC_CAST(weaponForm, TESForm, TESObjectWEAP) : nullptr;
			if (!weaponForm)
			{
				return;
			}

			EquipManager* equipMan = EquipManager::GetSingleton();
			if (!equipMan)
			{
				return;
			}

			TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);

			ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
				actor->extraData.GetByType(kExtraData_ContainerChanges));

			SInt32 currentCount = 0;
			bool wornRight = false;
			bool wornLeft = false;
			if (containerChanges && containerChanges->data)
			{
				InventoryEntryData* entryData = containerChanges->data->FindItemEntry(weaponForm);
				if (entryData)
				{
					currentCount = entryData->countDelta;

					BaseExtraList* rl = nullptr;
					BaseExtraList* ll = nullptr;
					entryData->GetExtraWornBaseLists(&rl, &ll);
					wornRight = rl != nullptr;
					wornLeft = ll != nullptr;
				}
			}

			// The weapon is not in the player's inventory by default, so add it first.
			if (currentCount <= 0)
			{
				VMClassRegistry* registry = (*g_skyrimVM) ? (*g_skyrimVM)->GetClassRegistry() : nullptr;
				if (registry && actorRef)
				{
					AddItem_Native(registry, 0, actorRef, weaponForm, 1, true);
				}
			}

			EquipTrace("PrepareAndEquip proxy=%08X count=%d wornRight=%d wornLeft=%d", weaponFormId, currentCount, wornRight ? 1 : 0, wornLeft ? 1 : 0);

			// Apply the shield's mesh and name to the proxy weapon form now (before the deferred equip rebuild).
			if (weapon)
			{
				ApplyShieldModelToProxyWeapon(weapon, shieldModelPath, shieldName);
			}

			// If the proxy weapon is currently worn, unequip it now so that next frame's equip is a
			// genuine re-equip that rebuilds the weapon's 3D from the new model path.
			if ((wornRight || wornLeft) && containerChanges && containerChanges->data)
			{
				InventoryEntryData* wornEntry = containerChanges->data->FindItemEntry(weaponForm);
				if (wornEntry)
				{
					BaseExtraList* rl = nullptr;
					BaseExtraList* ll = nullptr;
					wornEntry->GetExtraWornBaseLists(&rl, &ll);

					if (rl)
					{
						++s_internalProxyUnequipExpected;
						// preventEquip = true: do NOT let the engine auto-equip a replacement when the
						// proxy leaves the main hand. Otherwise it auto-equips the newly selected shield
						// (still in inventory), which fires a re-entrant shield equip event and ping-pongs
						// unequip<->equip forever, freezing the game when switching shields back to back.
						FreezeTrace("[gt] PrepareAndEquip stale-proxy UnequipItem(R) before");
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, weaponForm, rl, 1, GetRightHandSlot(), true, true, true, false, nullptr);
						FreezeTrace("[gt] PrepareAndEquip stale-proxy UnequipItem(R) after");
					}
					if (ll)
					{
						++s_internalProxyUnequipExpected;
						FreezeTrace("[gt] PrepareAndEquip stale-proxy UnequipItem(L) before");
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, weaponForm, ll, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
						FreezeTrace("[gt] PrepareAndEquip stale-proxy UnequipItem(L) after");
					}
				}
			}

			// Defer the equip to the next frame so the unequip above is processed first.
			if (g_task)
			{
				EquipTrace("PrepareAndEquip: EquipProxyWeaponTask queued");
				g_task->AddTask(new EquipProxyWeaponTask(actor->formID, weaponFormId, shieldModelPath, shieldName, meta));
			}
		}

		// Shields always land in the off hand. When the player asked for the main hand, we cancel
		// that by unequipping the shield from the off hand on the game thread, then equip the
		// configured weapon-shield to the main hand instead.
		class UnequipShieldFromOffHandTask : public TaskDelegate
		{
		public:
			UInt32 m_actorFormId;
			UInt32 m_armorFormId;
			std::string m_shieldModelPath;
			std::string m_shieldName;

			UnequipShieldFromOffHandTask(UInt32 actorFormId, UInt32 armorFormId, const std::string& shieldModelPath, const std::string& shieldName)
				: m_actorFormId(actorFormId)
				, m_armorFormId(armorFormId)
				, m_shieldModelPath(shieldModelPath)
				, m_shieldName(shieldName)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(UnequipShieldFromOffHandTask);
				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				if (!actor)
				{
					EndConversion();
					return;
				}

				TESForm* armorForm = LookupFormByID(m_armorFormId);
				if (!armorForm)
				{
					EndConversion();
					return;
				}

				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!equipMan)
				{
					EndConversion();
					return;
				}

				ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
					actor->extraData.GetByType(kExtraData_ContainerChanges));
				if (!containerChanges || !containerChanges->data)
				{
					EndConversion();
					return;
				}

				InventoryEntryData* entryData = containerChanges->data->FindItemEntry(armorForm);
				if (!entryData)
				{
					EndConversion();
					return;
				}

				// Shields are armor: they are recorded in the standard Worn extra list (reported
				// as the "right" list) regardless of the hand they visually occupy. So we unequip
				// the shield from whichever worn list holds it rather than assuming the off hand.
				BaseExtraList* rightList = nullptr;
				BaseExtraList* leftList = nullptr;
				entryData->GetExtraWornBaseLists(&rightList, &leftList);
				LOG_INFO("Weapon Unlocked VR: [inv] UnequipShieldFromOffHand armor=%08X wornRight=%d wornLeft=%d", m_armorFormId, rightList != nullptr, leftList != nullptr);
				EquipTrace("UnequipShieldFromOffHand start armor=%08X wornRight=%d wornLeft=%d model='%s'",
					m_armorFormId, rightList != nullptr, leftList != nullptr, m_shieldModelPath.c_str());

				// Re-read the INI first so per-tier proxy damage (and other tunables) reflect any
				// live edits on this very equip, then capture the shield's per-instance metadata
				// (durability/enchant/charge/armor/damage) BEFORE we unequip it so we can copy it
				// onto the proxy weapon that stands in for it.
				loadConfig();
				TESObjectARMO* shieldArmor = DYNAMIC_CAST(armorForm, TESForm, TESObjectARMO);
				const ShieldProxyMeta meta = CaptureShieldMeta(shieldArmor, rightList ? rightList : leftList);
				LOG_INFO("Weapon Unlocked VR: [inv] captured shield meta: hasHealth=%d health=%.2f enchant=%08X maxCharge=%u hasCharge=%d charge=%.1f armor=%.0f damage=%u baseEnchant=%08X",
					meta.hasHealth, meta.health,
					meta.enchant ? meta.enchant->formID : 0, meta.maxCharge,
					meta.hasCharge, meta.charge, meta.armorRating, meta.proxyDamage,
					(shieldArmor && shieldArmor->enchantable.enchantment) ? shieldArmor->enchantable.enchantment->formID : 0);

				bool didUnequip = false;

				if (rightList)
				{
					BSExtraData* cannotWear = rightList->GetByType(kExtraData_CannotWear);
					if (cannotWear)
					{
						rightList->Remove(kExtraData_CannotWear, cannotWear);
					}

					FreezeTrace("[gt] UnequipShieldFromOffHand UnequipItem(R) before (armor=%08X)", m_armorFormId);
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, armorForm, rightList, 1, GetRightHandSlot(), true, true, true, false, nullptr);
					FreezeTrace("[gt] UnequipShieldFromOffHand UnequipItem(R) after");
					didUnequip = true;
				}

				if (leftList)
				{
					BSExtraData* cannotWear = leftList->GetByType(kExtraData_CannotWear);
					if (cannotWear)
					{
						leftList->Remove(kExtraData_CannotWear, cannotWear);
					}

					FreezeTrace("[gt] UnequipShieldFromOffHand UnequipItem(L) before (armor=%08X)", m_armorFormId);
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, armorForm, leftList, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
					FreezeTrace("[gt] UnequipShieldFromOffHand UnequipItem(L) after");
					didUnequip = true;
				}

				if (didUnequip)
				{
					// Hand the previously-converted shield (if a different one) back to the player so
					// it is not lost when switching shields, then take the new shield out of the
					// inventory while the proxy stands in for it. These inventory mutations are done
					// from a deferred, settled task - doing them inline here (mid equip/unequip
					// transition) corrupts the worn extra list and hangs the engine.
					const UInt32 restoreFormId = (s_activeShieldFormId != 0 && s_activeShieldFormId != m_armorFormId)
						? s_activeShieldFormId
						: 0;
					s_activeShieldFormId = m_armorFormId;
					LOG_INFO("Weapon Unlocked VR: [inv] off-hand shield unequipped, scheduling convert (remove=%08X restore=%08X)", m_armorFormId, restoreFormId);
					ScheduleConvertShieldInventory(m_actorFormId, restoreFormId, m_armorFormId);

					// As soon as the shield is off, put the weapon-shield (wearing the shield's model)
					// in the main hand. This unequips any stale proxy weapon now and equips the
					// remodelled proxy next frame so its 3D rebuilds with the shield mesh.
					PrepareAndEquipShieldWeaponToMainHand(actor, m_shieldModelPath, m_shieldName, meta);
					EquipTrace("UnequipShieldFromOffHand done - convert scheduled (remove=%08X restore=%08X)", m_armorFormId, restoreFormId);
				}
				else
				{
					// Nothing to convert - release the lock so queued shield equips can proceed.
					EndConversion();
					LOG_INFO("Weapon Unlocked VR: [inv] UnequipShieldFromOffHand armor=%08X NOT worn - nothing unequipped, no convert scheduled", m_armorFormId);
				}
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		void ScheduleUnequipShieldFromOffHand(Actor* actor, TESForm* armorForm, const std::string& shieldModelPath, const std::string& shieldName)
		{
			if (!actor || !armorForm || !g_task)
			{
				return;
			}

			// Take the conversion lock for the whole chain (unequip shield -> re-model + equip proxy
			// -> inventory swap). It is released by ConvertShieldInventoryTask when the swap completes,
			// or by UnequipShieldFromOffHandTask if there was nothing to convert.
			BeginConversion();
			g_task->AddTask(new UnequipShieldFromOffHandTask(actor->formID, armorForm->formID, shieldModelPath, shieldName));
		}

		// Performs the shield inventory swap a few frames after the equip, once the engine has
		// finished the equip/unequip transition. Doing this inline during the equip event hangs the
		// game, so we wait until the new shield is no longer worn before removing it.
		class ConvertShieldInventoryTask : public TaskDelegate
		{
		public:
			UInt32 m_actorFormId;
			UInt32 m_restoreFormId;
			UInt32 m_removeFormId;
			int m_maxWaitFrames;  // hard cap waiting for the proxy to finish equipping (so the lock can't stick)
			int m_postSettle;     // short settle after the proxy is worn before mutating inventory

			ConvertShieldInventoryTask(UInt32 actorFormId, UInt32 restoreFormId, UInt32 removeFormId, int maxWaitFrames, int postSettle)
				: m_actorFormId(actorFormId)
				, m_restoreFormId(restoreFormId)
				, m_removeFormId(removeFormId)
				, m_maxWaitFrames(maxWaitFrames)
				, m_postSettle(postSettle)
			{
			}

			void Reschedule()
			{
				if (g_task)
				{
					g_task->AddTask(new ConvertShieldInventoryTask(m_actorFormId, m_restoreFormId, m_removeFormId, m_maxWaitFrames, m_postSettle));
				}
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(ConvertShieldInventoryTask);
				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				if (!actor)
				{
					EndConversion();
					return;
				}

				// Wait until the proxy weapon has actually finished equipping to the main hand
				// (EquipProxyWeaponTask ran and the engine completed the equip transition). Mutating
				// inventory mid equip/unequip transition corrupts the worn extra list and hangs the
				// engine. Gating on "proxy worn" is a clean done-signal; the frame cap is a failsafe so
				// the conversion lock can never get stuck if the proxy never reports worn.
				TESForm* proxyForm = LookupFormByID(GetProxyWeaponFormId());
				const bool proxyWorn = proxyForm && IsItemWorn(actor, proxyForm);
				if (!proxyWorn && m_maxWaitFrames > 0)
				{
					--m_maxWaitFrames;
					Reschedule();
					return;
				}

				// Proxy is in place (or we hit the failsafe cap). Mandatory settle AFTER the proxy
				// reports worn before touching inventory. "Worn" becomes true almost immediately
				// (within a frame or two of EquipProxyWeaponTask) but the equip transition, 3D
				// rebuild, and reparent are still in flight - removing the real shield any sooner
				// corrupts the worn extra list and hard-freezes the game (confirmed: 8 frames was
				// far too aggressive even on a first equip).
				if (m_postSettle > 0)
				{
					if (m_postSettle == kConvertPostSettleFrames)
					{
						LOG_INFO("Weapon Unlocked VR: [inv] convert: proxy worn, waiting %d frames before inventory swap", m_postSettle);
					}
					--m_postSettle;
					Reschedule();
					return;
				}

				TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);

				if (m_restoreFormId)
				{
					TESForm* restoreForm = LookupFormByID(m_restoreFormId);
					if (restoreForm)
					{
						LOG_INFO("Weapon Unlocked VR: [inv] convert: restoring previous shield %08X to inventory", m_restoreFormId);
						AddItemToInventory(actorRef, restoreForm, 1, true);
					}
				}

				TESForm* removeForm = m_removeFormId ? LookupFormByID(m_removeFormId) : nullptr;
				if (removeForm)
				{
					LOG_INFO("Weapon Unlocked VR: [inv] convert: removing shield %08X from inventory (inInv=%d)",
						m_removeFormId, IsItemInInventory(actor, removeForm));
					RemoveItemFromInventory(actorRef, removeForm, 1, true);
				}

				// Conversion fully done - release the lock so any queued shield equip can run next.
				EndConversion();
				LOG_INFO("Weapon Unlocked VR: [inv] convert: complete, conversion lock released");
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		void ScheduleConvertShieldInventory(UInt32 actorFormId, UInt32 restoreFormId, UInt32 removeFormId)
		{
			if (!g_task)
			{
				return;
			}
			// Wait up to ~1.5s for the proxy to become worn, then another mandatory ~1.5s settle
			// AFTER it reports worn before the inventory swap. Rapid shield cycling is handled by
			// the conversion lock + pending queue, not by rushing the inventory step.
			g_task->AddTask(new ConvertShieldInventoryTask(actorFormId, restoreFormId, removeFormId, 90, kConvertPostSettleFrames));
		}

		// When the proxy weapon leaves the main hand, take it back out of the inventory and hand the
		// real shield back to the player, reversing the conversion done on equip.
		class RestoreShieldTask : public TaskDelegate
		{
		public:
			UInt32 m_actorFormId;
			UInt32 m_proxyFormId;
			UInt32 m_shieldFormId;
			int m_framesLeft;

			RestoreShieldTask(UInt32 actorFormId, UInt32 proxyFormId, UInt32 shieldFormId, int framesLeft)
				: m_actorFormId(actorFormId)
				, m_proxyFormId(proxyFormId)
				, m_shieldFormId(shieldFormId)
				, m_framesLeft(framesLeft)
			{
			}

			void Reschedule()
			{
				if (g_task)
				{
					g_task->AddTask(new RestoreShieldTask(m_actorFormId, m_proxyFormId, m_shieldFormId, m_framesLeft));
				}
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(RestoreShieldTask);
				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				if (!actor)
				{
					return;
				}

				TESForm* proxyForm = LookupFormByID(m_proxyFormId);

				// Brief settle so we don't act on the same frame the unequip transition finishes (can
				// hang the game). We used to also wait for the proxy to be UNWORN, but when the engine
				// auto-re-equips the proxy to the now-empty main hand it stays worn forever during any
				// worn-gated wait - and skipping removal leaves both proxy and shield in inventory, or
				// force-stripping worn extras corrupts equip state and hard-freezes on the next equip.
				// Same pattern as the 2H RestoreWeaponTask fix.
				if (m_framesLeft > 0)
				{
					--m_framesLeft;
					Reschedule();
					return;
				}

				TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);
				TESForm* shieldForm = LookupFormByID(m_shieldFormId);

				if (proxyForm)
				{
					// If auto-re-equip put the proxy back on a hand, unequip it and remove it from
					// inventory IN THE SAME FRAME. Do NOT wait for the worn flag to clear here.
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
							++s_internalProxyUnequipExpected;
							CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, prl, 1, GetRightHandSlot(), true, true, true, false, nullptr);
						}
						if (equipMan && pll)
						{
							++s_internalProxyUnequipExpected;
							CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, pll, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
						}
						LOG_INFO("Weapon Unlocked VR: [inv] restore: proxy %08X was re-worn (auto-equip) - unequipped before removal", m_proxyFormId);
					}

					LOG_INFO("Weapon Unlocked VR: [inv] restore: removing proxy %08X from inventory", m_proxyFormId);
					RemoveItemFromInventory(actorRef, proxyForm, 1, true);
				}

				if (shieldForm)
				{
					int shoulderZone = 0;
					if (ShouldFinalizeAsShoulderHolster(m_shieldFormId, &shoulderZone))
					{
						if (shieldForm && !IsItemInInventory(actor, shieldForm))
						{
							LOG_INFO("Weapon Unlocked VR: [inv] restore: adding shield %08X back to inventory for shoulder holster cache", m_shieldFormId);
							AddItemToInventory(actorRef, shieldForm, 1, true);
						}
						FinalizeShoulderHolsterRestore(actor, m_shieldFormId, shoulderZone);
					}
					else
					{
						LOG_INFO("Weapon Unlocked VR: [inv] restore: adding shield %08X back to inventory", m_shieldFormId);
						AddItemToInventory(actorRef, shieldForm, 1, true);
					}
				}
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		// Equips a specific weapon or spell into the main hand or the off hand. Used to restore a
		// (weapon|spell) + shield combo: when a shield goes to the main hand (proxy) the off-hand
		// weapon/spell is knocked out and we re-equip it to the off hand; when a shield goes to the
		// off hand we move the last-known weapon/spell into the (free) main hand. A few settle frames
		// let the shield equip finish first.
		class EquipWeaponToHandTask : public TaskDelegate
		{
		public:
			UInt32 m_actorFormId;
			UInt32 m_formId;
			bool m_isSpell;
			bool m_toMainHand;
			int m_framesLeft;

			EquipWeaponToHandTask(UInt32 actorFormId, UInt32 formId, bool isSpell, bool toMainHand, int framesLeft)
				: m_actorFormId(actorFormId)
				, m_formId(formId)
				, m_isSpell(isSpell)
				, m_toMainHand(toMainHand)
				, m_framesLeft(framesLeft)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(EquipWeaponToHandTask);
				if (m_framesLeft > 0)
				{
					--m_framesLeft;
					if (g_task)
					{
						g_task->AddTask(new EquipWeaponToHandTask(m_actorFormId, m_formId, m_isSpell, m_toMainHand, m_framesLeft));
					}
					return;
				}

				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				TESForm* form = LookupFormByID(m_formId);
				if (!actor || !form)
				{
					return;
				}

				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!equipMan)
				{
					return;
				}

				// Resolve the target game-hand slot. Off hand is the opposite of the main hand.
				const bool mainHandIsLeftGameHand = IsMainHandLeftGameHand();
				const bool targetIsLeftSlot = m_toMainHand ? mainHandIsLeftGameHand : !mainHandIsLeftGameHand;
				BGSEquipSlot* slot = targetIsLeftSlot ? GetLeftHandSlot() : GetRightHandSlot();

				const char* nm = nullptr;
				TESFullName* fullName = DYNAMIC_CAST(form, TESForm, TESFullName);
				if (fullName)
				{
					nm = fullName->GetName();
				}

				if (m_isSpell)
				{
					SpellItem* spell = DYNAMIC_CAST(form, TESForm, SpellItem);
					if (!spell)
					{
						return;
					}

					// Already readied in the target hand? Leave it be.
					SpellItem* held = targetIsLeftSlot ? actor->leftHandSpell : actor->rightHandSpell;
					if (held == spell)
					{
						return;
					}

					CALL_MEMBER_FN(equipMan, EquipSpell)(actor, spell, slot);
					LOG_INFO("Weapon Unlocked VR: [offhand] equipped last known spell \"%s\" (record %08X) to %s hand",
						(nm && nm[0] != '\0') ? nm : "<unnamed>", m_formId, m_toMainHand ? "main" : "off");
					return;
				}

				if (form->formType != kFormType_Weapon)
				{
					return;
				}

				// Don't re-equip if the weapon is already in the target hand.
				if (actor->GetEquippedObject(targetIsLeftSlot) == form)
				{
					return;
				}

				CALL_MEMBER_FN(equipMan, EquipItem)(actor, form, nullptr, 1, slot, true, false, false, nullptr);
				LOG_INFO("Weapon Unlocked VR: [offhand] equipped last known weapon \"%s\" (record %08X) to %s hand",
					(nm && nm[0] != '\0') ? nm : "<unnamed>", m_formId, m_toMainHand ? "main" : "off");
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		void ScheduleEquipWeaponToHand(UInt32 actorFormId, UInt32 formId, bool isSpell, bool toMainHand, int frames)
		{
			if (formId == 0 || !g_task)
			{
				return;
			}
			g_task->AddTask(new EquipWeaponToHandTask(actorFormId, formId, isSpell, toMainHand, frames));
		}

		SpellItem* GetOffHandSpell(Actor* actor)
		{
			if (!actor)
			{
				return nullptr;
			}

			const bool offHandIsLeftSlot = !IsMainHandLeftGameHand();
			return offHandIsLeftSlot ? actor->leftHandSpell : actor->rightHandSpell;
		}

		SpellItem* GetMainHandSpell(Actor* actor)
		{
			if (!actor)
			{
				return nullptr;
			}

			const bool mainHandIsLeftSlot = IsMainHandLeftGameHand();
			return mainHandIsLeftSlot ? actor->leftHandSpell : actor->rightHandSpell;
		}

		SpellItem* GetHandSpell(Actor* actor, bool mainHand)
		{
			return mainHand ? GetMainHandSpell(actor) : GetOffHandSpell(actor);
		}

		bool OffHandHasRealShield(Actor* actor)
		{
			if (!actor)
			{
				return false;
			}

			const bool offHandIsLeftSlot = !IsMainHandLeftGameHand();
			return IsShield(actor->GetEquippedObject(offHandIsLeftSlot));
		}

		bool MainHandHasEquippedWeapon(Actor* actor)
		{
			if (!actor)
			{
				return false;
			}

			const bool mainHandIsLeftSlot = IsMainHandLeftGameHand();
			TESForm* mainForm = actor->GetEquippedObject(mainHandIsLeftSlot);
			if (!mainForm || mainForm->formType != kFormType_Weapon)
			{
				return false;
			}

			if (mainForm->formID == GetProxyWeaponFormId() || IsManaged2HProxyForm(mainForm->formID))
			{
				return false;
			}

			return !IsTwoHandedMeleeWeapon(mainForm);
		}

		bool OffHandHasEquippedWeapon(Actor* actor)
		{
			if (!actor)
			{
				return false;
			}

			const bool offHandIsLeftSlot = !IsMainHandLeftGameHand();
			TESForm* offForm = actor->GetEquippedObject(offHandIsLeftSlot);
			if (!offForm || offForm->formType != kFormType_Weapon)
			{
				return false;
			}

			if (offForm->formID == GetProxyWeaponFormId() || IsManaged2HProxyForm(offForm->formID))
			{
				return false;
			}

			if (IsShield(offForm))
			{
				return false;
			}

			return !IsTwoHandedMeleeWeapon(offForm);
		}

		bool ProxyShieldOffHandManualCastEligibleImpl(Actor* actor)
		{
			if (!actor || s_activeShieldFormId == 0 || OffHandHasEquippedWeapon(actor))
			{
				return false;
			}

			if (!s_lastOffHandIsSpell)
			{
				return false;
			}

			return GetOffHandSpell(actor) != nullptr;
		}

		void DisarmProxyShieldOffHandManualCastImpl()
		{
			if (!s_proxyShieldOffManualCastArmed)
			{
				return;
			}

			s_proxyShieldOffManualCastArmed = false;
			StopProxyShieldOffHandManualCast();
			LOG_INFO("Weapon Unlocked VR: [block+spell] proxy shield manual off-hand casting disarmed -> vanilla casting restored");
		}

		bool OffHandShieldMainHandManualCastMaintainEligibleImpl(Actor* actor)
		{
			if (!actor || s_activeShieldFormId != 0 || MainHandHasEquippedWeapon(actor))
			{
				return false;
			}

			return s_lastMainHandOccupantIsSpell;
		}

		bool OffHandShieldMainHandManualCastCanCastImpl(Actor* actor)
		{
			return OffHandShieldMainHandManualCastMaintainEligibleImpl(actor)
				&& GetMainHandSpell(actor) != nullptr;
		}

		bool OffHandShieldMainHandManualCastArmEligibleImpl(Actor* actor)
		{
			if (!OffHandShieldMainHandManualCastCanCastImpl(actor))
			{
				return false;
			}

			return OffHandHasRealShield(actor);
		}

		// Legacy name used by the block poll for first-block arming.
		bool OffHandShieldMainHandManualCastEligibleImpl(Actor* actor)
		{
			return OffHandShieldMainHandManualCastArmEligibleImpl(actor);
		}

		void DisarmOffHandShieldMainHandManualCastImpl()
		{
			if (!s_offHandShieldMainManualCastArmed)
			{
				return;
			}

			s_offHandShieldMainManualCastArmed = false;
			StopOffHandShieldMainHandManualCast();
			LOG_INFO("Weapon Unlocked VR: [block+spell] off-hand shield manual main-hand casting disarmed -> vanilla casting restored");
		}

		// On game load, any proxy weapon left sitting in the player's inventory from a previous
		// session is a leftover (the proxy is only ever a transient stand-in for a shield). Wait a
		// short settle window for the save to finish loading, then strip it out.
		class CleanupStrayProxyTask : public TaskDelegate
		{
		public:
			UInt32 m_actorFormId;
			UInt32 m_proxyFormId;
			int m_settleFramesLeft;

			CleanupStrayProxyTask(UInt32 actorFormId, UInt32 proxyFormId, int settleFramesLeft)
				: m_actorFormId(actorFormId)
				, m_proxyFormId(proxyFormId)
				, m_settleFramesLeft(settleFramesLeft)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(CleanupStrayProxyTask);
				if (m_settleFramesLeft > 0)
				{
					--m_settleFramesLeft;
					if (g_task)
					{
						g_task->AddTask(new CleanupStrayProxyTask(m_actorFormId, m_proxyFormId, m_settleFramesLeft));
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

				// If the proxy is the currently active shield stand-in, leave it alone.
				if (s_activeShieldFormId != 0)
				{
					return;
				}

				if (!IsItemInInventory(actor, proxyForm))
				{
					return;
				}

				const bool wasWorn = IsItemWorn(actor, proxyForm);
				TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);

				if (wasWorn)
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
						++s_internalProxyUnequipExpected;
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, prl, 1, GetRightHandSlot(), true, true, true, false, nullptr);
					}
					if (equipMan && pll)
					{
						++s_internalProxyUnequipExpected;
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, pll, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
					}
					LOG_INFO("Weapon Unlocked VR: [load] stray proxy %08X was worn - unequipped before removal", m_proxyFormId);
				}

				// The proxy is a transient stand-in whose runtime name/model don't survive a hard load,
				// so the only reliable record of the real shield is the form id we persisted to the
				// co-save. If we recovered one, give that shield back BEFORE removing the proxy so the
				// player doesn't lose it across a save -> desktop -> reload cycle.
				if (s_persistedShieldFormId != 0)
				{
					TESForm* shieldForm = LookupFormByID(s_persistedShieldFormId);
					if (shieldForm)
					{
						const char* sn = nullptr;
						TESFullName* shieldName = DYNAMIC_CAST(shieldForm, TESForm, TESFullName);
						if (shieldName)
						{
							sn = shieldName->GetName();
						}
						LOG_INFO("Weapon Unlocked VR: [load] restoring persisted shield \"%s\" (%08X) on load (proxy %s)",
							(sn && sn[0] != '\0') ? sn : "<unnamed>", s_persistedShieldFormId,
							wasWorn ? "was equipped" : "was in inventory");
						AddItemToInventory(actorRef, shieldForm, 1, true);
					}
					else
					{
						LOG_INFO("Weapon Unlocked VR: [load] persisted shield %08X could not be resolved - not restored", s_persistedShieldFormId);
					}
					s_persistedShieldFormId = 0;
				}

				RemoveItemFromInventory(actorRef, proxyForm, 1000, true);
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		void HandleProxyWeaponUnequipped(Actor* actor)
		{
			if (!actor || s_activeShieldFormId == 0 || !g_task)
			{
				return;
			}

			const UInt32 shieldFormId = s_activeShieldFormId;
			s_activeShieldFormId = 0;

			// Shield is genuinely being put away - clear any pending re-seat so the next shield + 2H
			// combo starts from a clean slate (fixes the "models swapped on the 2nd attempt" case).
			s_reseatShieldPending = false;
			s_reseatScheduled = false;
			s_reparentExclude3rd = nullptr;
			s_reparentExclude1st = nullptr;
			s_offHand2HModelBasename.clear();

			// Detach the shield mesh we parked on the WEAPON bone so it doesn't linger as an orphan
			// (with leftover collision) once the proxy is gone. Done on the HIGGS pre-physics thread.
			s_detachReparentedMeshesPending = true;
			s_pendingDetachMesh3rd = s_reparentedMesh3rd.m_pObject;
			s_pendingDetachMesh1st = s_reparentedMesh1st.m_pObject;
			s_reparentedMesh3rd = nullptr;
			s_reparentedMesh1st = nullptr;
			s_detachDelayRunsLeft = shieldDetachDelayFrames > 0 ? shieldDetachDelayFrames : 0;
			EquipTrace("proxy unequipped (shield %08X) - detach of moved mesh scheduled in %d frame(s)", shieldFormId, s_detachDelayRunsLeft);

			// The shield's enchantment was granted to the player as a constant-effect ability while
			// the proxy was held; remove it now that the shield is being put away.
			RemoveProxyEnchantSpellFromPlayer();

			DisarmProxyShieldOffHandManualCastImpl();

			LOG_INFO("Weapon Unlocked VR: [inv] HandleProxyWeaponUnequipped -> scheduling restore of shield %08X, remove proxy", shieldFormId);
			g_task->AddTask(new RestoreShieldTask(actor->formID, GetProxyWeaponFormId(), shieldFormId, 30));
		}

		// Deferred proxy "stow" check. Scheduled when the proxy leaves the main hand. If a main-hand
		// shield equip (a switch) cancels s_pendingProxyStow before this fires, we do nothing - the
		// switch flow handles restoring the previous shield. Otherwise it's a genuine stow and we
		// restore the shield / remove the proxy.
		class ProxyStowTask : public TaskDelegate
		{
		public:
			UInt32 m_actorFormId;
			int m_framesLeft;

			ProxyStowTask(UInt32 actorFormId, int framesLeft)
				: m_actorFormId(actorFormId)
				, m_framesLeft(framesLeft)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(ProxyStowTask);
				if (!s_pendingProxyStow)
				{
					// A shield switch took over; nothing to stow.
					return;
				}

				// An OFF-hand 2H proxy equip is keeping the shield in play and will re-seat it to the
				// main hand. The proxy leaving the main hand was the engine displacing it (the original
				// 2H weapon is genuinely two-handed) - NOT the player stowing the shield. Don't stow.
				if (s_reseatShieldPending)
				{
					s_pendingProxyStow = false;
					LOG_INFO("Weapon Unlocked VR: [reseat] stow suppressed - re-seat pending (shield stays for off-hand 2H)");
					return;
				}

				if (m_framesLeft > 0)
				{
					--m_framesLeft;
					if (g_task)
					{
						g_task->AddTask(new ProxyStowTask(m_actorFormId, m_framesLeft));
					}
					return;
				}

				s_pendingProxyStow = false;

				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				if (actor)
				{
					const UInt32 proxyFormId = GetProxyWeaponFormId();
					if (IsProxyThrowUnequipPending(proxyFormId))
					{
						LOG_INFO("Weapon Unlocked VR: [throw] deferred proxy stow confirmed (throw) -> delaying restore of shield %08X", s_activeShieldFormId);
						ScheduleDelayedThrowProxyRestore(actor, proxyFormId);
						return;
					}

					LOG_INFO("Weapon Unlocked VR: [inv] deferred proxy stow confirmed (no switch followed) -> restore shield %08X", s_activeShieldFormId);
					HandleProxyWeaponUnequipped(actor);
				}
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		bool s_throwCatchRedirectScheduled = false;

		// After a throw, re-equipping the proxy or original within ProxyRemovalDelayMs is redirected
		// through the spellwheel/holster convert pipeline on the throw hand (unequip proxy, equip original).
		class ThrowCatchRedirectTask : public TaskDelegate
		{
		public:
			UInt32 m_actorFormId = 0;
			UInt32 m_proxyFormId = 0;
			UInt32 m_originalFormId = 0;
			bool m_vrControllerIsLeft = false;
			bool m_intendedMainHand = false;
			int m_framesLeft = 0;

			ThrowCatchRedirectTask(
				UInt32 actorFormId,
				UInt32 proxyFormId,
				UInt32 originalFormId,
				bool vrControllerIsLeft,
				bool intendedMainHand,
				int framesLeft)
				: m_actorFormId(actorFormId)
				, m_proxyFormId(proxyFormId)
				, m_originalFormId(originalFormId)
				, m_vrControllerIsLeft(vrControllerIsLeft)
				, m_intendedMainHand(intendedMainHand)
				, m_framesLeft(framesLeft)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(ThrowCatchRedirectTask);
				if (m_framesLeft > 0)
				{
					--m_framesLeft;
					if (g_task)
					{
						g_task->AddTask(new ThrowCatchRedirectTask(
							m_actorFormId, m_proxyFormId, m_originalFormId,
							m_vrControllerIsLeft, m_intendedMainHand, m_framesLeft));
					}
					return;
				}

				s_throwCatchRedirectScheduled = false;

				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				TESForm* originalForm = LookupFormByID(m_originalFormId);
				TESForm* proxyForm = LookupFormByID(m_proxyFormId);
				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!actor || !originalForm || !equipMan)
				{
					return;
				}

				CancelProxyThrowUnequipPending(m_proxyFormId);
				s_pendingProxyStow = false;
				Cancel2HProxyPendingStow(m_proxyFormId);

				TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);
				if (actorRef)
				{
					if (RestoreSoftHidden2HWeapon(actor, m_originalFormId))
					{
						LOG_INFO("Weapon Unlocked VR: [throw] catch re-equip: un-hid soft-hidden original %08X for pipeline", m_originalFormId);
					}
					else if (!IsItemInInventory(actor, originalForm))
					{
						AddItemToInventory(actorRef, originalForm, 1, true);
						LOG_INFO("Weapon Unlocked VR: [throw] catch re-equip: restored original %08X to inventory for pipeline", m_originalFormId);
					}
				}

				BeginProxyThrowReEquipRedirect(m_proxyFormId);

				if (proxyForm && IsItemWorn(actor, proxyForm))
				{
					BaseExtraList* rightList = nullptr;
					BaseExtraList* leftList = nullptr;
					ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
						actor->extraData.GetByType(kExtraData_ContainerChanges));
					if (containerChanges && containerChanges->data)
					{
						InventoryEntryData* entry = containerChanges->data->FindItemEntry(proxyForm);
						if (entry)
						{
							entry->GetExtraWornBaseLists(&rightList, &leftList);
						}
					}

					if (rightList)
					{
						++s_internalProxyUnequipExpected;
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, rightList, 1, GetRightHandSlot(), true, true, true, false, nullptr);
					}
					if (leftList)
					{
						++s_internalProxyUnequipExpected;
						CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, leftList, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
					}

					LOG_INFO("Weapon Unlocked VR: [throw] catch re-equip: unequipped proxy %08X before convert pipeline", m_proxyFormId);
				}

				EquipOriginalItemViaIntentPipeline(actor, originalForm, m_intendedMainHand, m_vrControllerIsLeft);
				EndProxyThrowReEquipRedirect(m_proxyFormId);
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		// Re-equips the proxy shield to the main hand after an OFF-hand 2H proxy has settled in the off
		// hand. The original (genuinely two-handed) 2H weapon equip knocked the proxy shield out of the
		// main hand; we cancelled the stow, and now put the proxy shield back so the player keeps shield
		// (main) + 2H (off). Before the re-equip we snapshot the off-hand 2H mesh living on each SHIELD
		// bone so the reparent can skip it and move only the freshly-attached shield mesh to WEAPON.
		class ReseatShieldToMainHandTask : public TaskDelegate
		{
		public:
			UInt32 m_actorFormId;
			int m_waitFramesLeft;	// max frames to wait for the off-hand 2H mesh to attach

			ReseatShieldToMainHandTask(UInt32 actorFormId, int waitFramesLeft)
				: m_actorFormId(actorFormId)
				, m_waitFramesLeft(waitFramesLeft)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(ReseatShieldToMainHandTask);
				TESForm* actorForm = LookupFormByID(m_actorFormId);
				Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
				if (!actor || s_activeShieldFormId == 0)
				{
					// Shield is gone (genuinely stowed) - abandon the re-seat.
					s_reseatShieldPending = false;
					s_reseatScheduled = false;
					return;
				}

				// Capture the off-hand 2H mesh on each SHIELD bone. The reparent must skip THIS mesh and
				// move only the freshly re-equipped shield mesh. The 2H mesh attaches a few frames after
				// the 2H proxy is equipped, so wait until it is actually present before we re-equip the
				// shield (capturing too early gives a null exclude and the reparent then grabs the wrong
				// mesh - the bug where the models end up swapped on repeated attempts).
				PlayerCharacter* player = *g_thePlayer;
				NiAVObject* exclude3rd = player && player->GetNiNode()
					? FirstChildMesh(FindNodeByNameCI(player->GetNiNode(), "SHIELD", 60)) : nullptr;
				NiAVObject* exclude1st = player && player->firstPersonSkeleton
					? FirstChildMesh(FindNodeByNameCI(player->firstPersonSkeleton, "SHIELD", 60)) : nullptr;

				// Off-hand 2H mesh not attached yet - wait a few more frames (bounded), then proceed.
				if (!exclude3rd && !exclude1st && m_waitFramesLeft > 0)
				{
					--m_waitFramesLeft;
					if (g_task)
					{
						g_task->AddTask(new ReseatShieldToMainHandTask(m_actorFormId, m_waitFramesLeft));
					}
					return;
				}

				// Allow a new re-seat to be scheduled, but KEEP s_reseatShieldPending true until the
				// reparent finishes (cleared in PollShieldReparent). The re-equip below can trigger a
				// transient proxy unequip event; leaving the stow suppressed for the whole window stops
				// that from restoring the original shield to inventory (the "original stuck in inventory"
				// bug). The reparent completion / deadline clears the flag.
				s_reseatScheduled = false;

				const UInt32 proxyFormId = GetProxyWeaponFormId();
				TESForm* proxyForm = proxyFormId ? LookupFormByID(proxyFormId) : nullptr;
				TESObjectWEAP* weapon = proxyForm ? DYNAMIC_CAST(proxyForm, TESForm, TESObjectWEAP) : nullptr;
				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!proxyForm || !weapon || !equipMan)
				{
					s_reseatShieldPending = false;
					return;
				}

				// Make sure the proxy weapon is in the inventory (it normally still is while active).
				TESObjectREFR* actorRef = DYNAMIC_CAST(actor, Actor, TESObjectREFR);
				ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
					actor->extraData.GetByType(kExtraData_ContainerChanges));
				SInt32 currentCount = 0;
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
					VMClassRegistry* registry = (*g_skyrimVM) ? (*g_skyrimVM)->GetClassRegistry() : nullptr;
					if (registry && actorRef)
					{
						AddItem_Native(registry, 0, actorRef, proxyForm, 1, true);
					}
				}

				const bool mainHandIsLeftGameHand = IsMainHandLeftGameHand();
				BGSEquipSlot* mainSlot = mainHandIsLeftGameHand ? GetLeftHandSlot() : GetRightHandSlot();

				// Keep HIGGS weapon collision off for the proxy hand through the re-equip/reparent.
				if (higgsInterface)
				{
					const bool mainHandVRisLeft = GameHandToVRController(mainHandIsLeftGameHand);
					if (!higgsInterface->IsWeaponCollisionDisabled(mainHandVRisLeft))
					{
						higgsInterface->DisableWeaponCollision(mainHandVRisLeft);
					}
					s_proxyWeaponCollisionDisabled = true;
					s_proxyCollisionHandIsLeft = mainHandVRisLeft;
				}

				LOG_INFO("Weapon Unlocked VR: [reseat] re-equipping proxy shield %08X to main hand (off-hand 2H present); exclude3rd=%p exclude1st=%p",
					proxyFormId, (void*)exclude3rd, (void*)exclude1st);
				CALL_MEMBER_FN(equipMan, EquipItem)(actor, proxyForm, nullptr, 1, mainSlot, true, false, false, nullptr);

				// The original shield must NEVER sit in inventory while its proxy is equipped. A transient
				// stow during this combo can restore it, so unconditionally remove it again here.
				TESForm* originalShieldForm = LookupFormByID(s_activeShieldFormId);
				if (originalShieldForm && actorRef)
				{
					ExtraContainerChanges* cc = static_cast<ExtraContainerChanges*>(
						actor->extraData.GetByType(kExtraData_ContainerChanges));
					SInt32 origCount = 0;
					if (cc && cc->data)
					{
						InventoryEntryData* e = cc->data->FindItemEntry(originalShieldForm);
						if (e)
						{
							origCount = e->countDelta;
						}
					}
					if (origCount > 0)
					{
						RemoveItemFromInventory(actorRef, originalShieldForm, origCount, true);
						LOG_INFO("Weapon Unlocked VR: [reseat] removed original shield %08X from inventory (proxy equipped)", s_activeShieldFormId);
					}
				}

				// Arm the reparent, THEN set the exclude (BeginShieldReparentPolling clears it).
				BeginShieldReparentPolling(m_actorFormId);
				s_reparentExclude3rd = exclude3rd;
				s_reparentExclude1st = exclude1st;
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		// Called by the 2H module when an OFF-hand 2H weapon equip begins while a proxy shield is in the
		// main hand. The genuinely two-handed original weapon will displace the proxy shield from the
		// main hand; without this the shield would be stowed. We cancel that stow and schedule a re-seat
		// of the proxy shield back to the main hand once the 2H proxy settles in the off hand.
		void NotifyOffHand2HEquipKeepShieldImpl()
		{
			if (s_activeShieldFormId == 0)
			{
				return;
			}

			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			if (s_pendingProxyStow)
			{
				s_pendingProxyStow = false;
				LOG_INFO("Weapon Unlocked VR: [reseat] off-hand 2H equip -> cancelled pending shield stow (keeping shield in main hand)");
			}

			// Suppress all stows until the re-seat completes. The 2H conversion (which displaced the
			// shield) is still running; the re-seat itself is deferred until NotifyOffHand2HProxyReady
			// fires (after the 2H proxy is actually in the off hand), so we never race the conversion.
			s_reseatShieldPending = true;
			LOG_INFO("Weapon Unlocked VR: [reseat] keeping shield - will re-seat to main hand once off-hand 2H proxy settles");
		}

		// Main-hand 2H equip while a proxy shield is active: swap the shield out (restore the real
		// shield, remove the proxy from inventory). Cancels any stale off-hand-2H re-seat that would
		// otherwise leave the proxy dummy orphaned in inventory.
		void NotifyMainHand2HEquipStowShieldImpl(Actor* actor)
		{
			if (!actor || s_activeShieldFormId == 0)
			{
				return;
			}

			if (s_reseatShieldPending || s_reseatScheduled)
			{
				LOG_INFO("Weapon Unlocked VR: [inv] main-hand 2H swap -> cancelling pending shield re-seat (off-hand 2H combo aborted)");
			}

			s_reseatShieldPending = false;
			s_reseatScheduled = false;
			s_reparentExclude3rd = nullptr;
			s_reparentExclude1st = nullptr;
			s_offHand2HModelBasename.clear();
			s_pendingProxyStow = false;

			LOG_INFO("Weapon Unlocked VR: [inv] main-hand 2H swap -> stowing proxy shield (original %08X)", s_activeShieldFormId);
			HandleProxyWeaponUnequipped(actor);
		}

		// Called by the 2H module once the OFF-hand 2H proxy is actually equipped in the off hand. Now it
		// is safe to re-seat the proxy shield to the main hand: the 2H conversion's equips are done (no
		// race), and the off-hand 2H mesh is (about to be) attached so the reparent can identify it.
		void NotifyOffHand2HProxyReadyImpl(const char* twoHandModelPath)
		{
			if (!s_reseatShieldPending || s_reseatScheduled || s_activeShieldFormId == 0)
			{
				return;
			}

			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			// Record the off-hand 2H model basename so the reparent can tell the 2H mesh apart from the
			// shield mesh when they share the SHIELD bone.
			s_offHand2HModelBasename = ModelBasenameLower(twoHandModelPath ? twoHandModelPath : "");

			s_reseatScheduled = true;
			if (g_task)
			{
				// Small initial delay, then the task waits (bounded) for the 2H mesh to attach before
				// re-equipping the shield, so the exclude capture is always valid.
				g_task->AddTask(new ReseatShieldToMainHandTask(player->formID, 90));
			}
			LOG_INFO("Weapon Unlocked VR: [reseat] off-hand 2H proxy ready -> scheduling proxy shield re-seat to main hand");
		}

		// ---------------------------------------------------------------------------------------------
		// Diagnostics for the "off-hand weapon renders on the proxy/main hand" problem.
		//
		// The proxy is a one-handed WEAPON in the main hand whose mesh is a shield .nif. Shield meshes
		// carry Prn="SHIELD", so the engine first hangs the proxy mesh off the SHIELD (off-hand) node;
		// our re-parent then moves it onto the WEAPON (main-hand) node. When the player equips a real
		// 1H weapon to the off hand, the engine has to decide which physical "WEAPON"/"SHIELD" node the
		// new mesh attaches to - and that decision gets confused by the proxy occupying the main hand.
		//
		// To pin down exactly where the off-hand weapon mesh lands (which node, which hand) we dump the
		// WEAPON/SHIELD nodes and their child meshes a few frames after the equip, for both skeletons.
		// ---------------------------------------------------------------------------------------------
		void DumpHandNodesRec(NiAVObject* node, int depth, int maxDepth)
		{
			if (!node || depth > maxDepth)
			{
				return;
			}

			if (node->m_name && (_stricmp(node->m_name, "WEAPON") == 0 || _stricmp(node->m_name, "SHIELD") == 0))
			{
				const NiPoint3 p = node->m_worldTransform.pos;
				NiNode* asNode = node->GetAsNiNode();
				const int childCount = asNode ? asNode->m_children.m_emptyRunStart : 0;
				LOG_INFO("Weapon Unlocked VR: [diag]   node '%s' worldPos(%.1f, %.1f, %.1f) children=%d (worldX<0 = left hand)",
					node->m_name, p.x, p.y, p.z, childCount);
				if (asNode)
				{
					for (UInt16 i = 0; i < asNode->m_children.m_emptyRunStart; ++i)
					{
						NiAVObject* c = asNode->m_children.m_data[i];
						LOG_INFO("Weapon Unlocked VR: [diag]     child[%u] '%s'", i, (c && c->m_name) ? c->m_name : "(null)");
					}
				}
			}

			NiNode* n = node->GetAsNiNode();
			if (n)
			{
				for (UInt16 i = 0; i < n->m_children.m_emptyRunStart; ++i)
				{
					DumpHandNodesRec(n->m_children.m_data[i], depth + 1, maxDepth);
				}
			}
		}

		void DumpHandAttachState(const char* when)
		{
			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			LOG_INFO("Weapon Unlocked VR: [diag] === WEAPON/SHIELD node attach state (%s) ===", when);
			if (player->GetNiNode())
			{
				LOG_INFO("Weapon Unlocked VR: [diag] -- 3rd person skeleton --");
				DumpHandNodesRec(player->GetNiNode(), 0, 70);
			}
			if (player->firstPersonSkeleton)
			{
				LOG_INFO("Weapon Unlocked VR: [diag] -- 1st person skeleton --");
				DumpHandNodesRec(player->firstPersonSkeleton, 0, 70);
			}
			LOG_INFO("Weapon Unlocked VR: [diag] === end attach state ===");
		}

		// Dumps the hand-node attach state a few frames after an off-hand weapon is equipped, once the
		// engine has finished building/attaching the new mesh.
		class HandAttachDiagTask : public TaskDelegate
		{
		public:
			UInt32 m_weaponFormId;
			int m_framesLeft;

			HandAttachDiagTask(UInt32 weaponFormId, int framesLeft)
				: m_weaponFormId(weaponFormId)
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
						g_task->AddTask(new HandAttachDiagTask(m_weaponFormId, m_framesLeft));
					}
					return;
				}

				char buf[64];
				sprintf_s(buf, "off-hand weapon %08X equipped", m_weaponFormId);
				DumpHandAttachState(buf);
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		// Updates the spellwheel orb state each physics step so we always have the latest
		// open/closed state and which controller's trigger is pulling the selection.
		void UpdateSpellWheelTracking()
		{
			const int lh = static_cast<int>(vlibGetSetting("bLeftHandedMode:VRInput"));
			if (lh >= 0 && lh != leftHandedMode)
			{
				leftHandedMode = lh;
			}

			if (!s_spellwheelInterface)
			{
				return;
			}

			const bool mainOpen = s_spellwheelInterface->IsMainWheelOpen();
			const bool secondaryOpen = s_spellwheelInterface->IsSecondaryWheelOpen();

			if (mainOpen || secondaryOpen || s_wasMainWheelOpen || s_wasSecondaryWheelOpen)
			{
				MarkSpellwheelActivity();
			}

			if (secondaryOpen)
			{
				// Secondary wheel is the off-hand wheel.
				MarkSpellwheelHandIntent(SpellwheelHandIntent::OffHand);
			}
			else if (mainOpen)
			{
				bool leftTrigger = false;
				bool rightTrigger = false;
				GetControllerTrigger(true, leftTrigger);
				GetControllerTrigger(false, rightTrigger);

				const bool offHandTrigger =
					(leftTrigger && IsOffHandVRController(true)) ||
					(rightTrigger && IsOffHandVRController(false));
				const bool mainHandTrigger =
					(leftTrigger && !IsOffHandVRController(true)) ||
					(rightTrigger && !IsOffHandVRController(false));

				if (offHandTrigger)
				{
					MarkSpellwheelHandIntent(SpellwheelHandIntent::OffHand);
				}
				else if (mainHandTrigger)
				{
					MarkSpellwheelHandIntent(SpellwheelHandIntent::MainHand);
				}
			}

			s_wasMainWheelOpen = mainOpen;
			s_wasSecondaryWheelOpen = secondaryOpen;
		}

		// --- Blocking-stance detection ---------------------------------------------------------
		// True while the proxy weapon-shield is held out in front of the player with its face
		// pointing forward (a defensive "raise the shield to block" pose).
		bool s_inBlockingStance = false;
		int s_blockStanceStableCount = 0;
		std::chrono::steady_clock::time_point s_lastBlockDebugLog{};

		// True while one of our 2H proxy weapons is held out in front of the player at a diagonal
		// (semi horizontal/vertical, like one stroke of an X) - a two-handed blocking stance.
		bool s_in2HBlockingStance = false;
		int s_2hBlockStanceStableCount = 0;
		std::chrono::steady_clock::time_point s_last2HBlockDebugLog{};
		// 2H block driver state. We follow DualWieldBlockVR's mechanism exactly: the block is applied
		// PURELY with blockStart/blockStop animation-graph events (no forcing of the internal flag or the
		// IsBlocking graph variable - forcing fights the engine and stops the block engaging). The two
		// cooldown counters throttle how often we attempt a start/stop, exactly like DWBVR. Declared
		// below, after kNumPrevIsBlocking (its ring buffer s_2hPrevIsBlocking needs that constant).

		// We mirror our detected stance onto the game's REAL block state with blockStart/blockStop
		// animation-graph events (same approach as DualWieldBlockVR). blockStart/blockStop are sent
		// ONCE, on the edges of OUR desired stance (enter -> blockStart, leave -> blockStop), never on
		// a timer while the stance is held. Re-firing blockStart restarts the shield-raise animation;
		// the previous cooldown-based version re-fired it every ~10 frames whenever the game's
		// "IsBlocking" graph variable hadn't latched true yet (it can take longer than that to settle),
		// which restarted the raise mid-establishment in a loop - the visible cycling.
		//
		// As a safety net we re-assert a held block only if the game has genuinely dropped IsBlocking
		// for a sustained window (kBlockReestablishFrames). The N-frame majority smoothing first hides
		// the single-frame IsBlocking dip that happens when a hit is parried, so neither the parry dip
		// nor the normal raise-settle delay is mistaken for a dropped block.
		constexpr int kNumPrevIsBlocking = 5;
		bool s_prevIsBlocking[kNumPrevIsBlocking] = { false, false, false, false, false };
		bool s_blockTargetPrev = false;
		int s_blockMissFrames = 0;
		std::chrono::steady_clock::time_point s_lastBlockForceLog{};
		// True while we are force-holding a dual-wield block (graph variable + internal flag pinned on
		// every frame). Lets us cleanly release the force when the stance ends or the off-hand weapon
		// goes away.
		bool s_dualBlockForced = false;

		// ~0.5s at 90Hz: long enough that establishment lag/parry dips never re-trigger, short enough
		// that a block the game truly cancelled (e.g. stagger) re-raises while the pose is still held.
		constexpr int kBlockReestablishFrames = 45;

		// 2H block driver state (DualWieldBlockVR-style). Its own IsBlocking ring buffer so the shield
		// and 2H parry-dip smoothing never corrupt each other, plus DWBVR's start/stop cooldowns.
		bool s_2hPrevIsBlocking[kNumPrevIsBlocking] = { false, false, false, false, false };
		constexpr int k2HBlockCooldownFrames = 30; // DWBVR's blockCooldown: min frames between start/stop attempts
		int s_2hBlockStartCooldown = 0;
		int s_2hBlockStopCooldown = 0;

		// Game setting fMeleeLinearVelocityThreshold_Blocking (SkyrimVR 1.4.15). The engine refuses to
		// engage / sustain a WEAPON block while the weapon is moving faster than this, so swinging the
		// 2H weapon up into the pose otherwise cancels the block immediately. DWBVR overrides it once at
		// DataLoaded so weapon blocks engage reliably. (Shields use a different path, hence they worked
		// without this.)
		RelocPtr<float> g_fMeleeLinearVelocityThreshold_Blocking(0x1EAE518);

		// Fires an animation-graph event on the player (vfunc index 1 = NotifyAnimationGraph), which
		// is how blocking is induced/stopped - same approach as DualWieldBlockVR.
		void NotifyPlayerAnimGraph(Actor* actor, const BSFixedString& eventName)
		{
			if (!actor)
			{
				return;
			}
			IAnimationGraphManagerHolder* holder = &actor->animGraphHolder;
			UInt64* vtbl = *reinterpret_cast<UInt64**>(holder);
			typedef bool(*_NotifyAnimationGraph)(IAnimationGraphManagerHolder*, const BSFixedString&);
			reinterpret_cast<_NotifyAnimationGraph>(vtbl[1])(holder, eventName);
		}

		// Majority-smoothed read of the game's own "IsBlocking" animation graph variable (vfunc 0x12
		// = GetAnimationVariableBool). When a blow is parried the engine flips IsBlocking to 0 for a
		// single frame then back to 1; taking the mode over the last few frames hides that dip so we
		// treat a held block as continuously blocking.
		bool GetIsBlockingMode(Actor* actor)
		{
			static BSFixedString s_isBlocking("IsBlocking");
			bool isBlocking = false;
			IAnimationGraphManagerHolder* holder = &actor->animGraphHolder;
			UInt64* vtbl = *reinterpret_cast<UInt64**>(holder);
			typedef bool(*_GetAnimationVariableBool)(IAnimationGraphManagerHolder*, const BSFixedString&, bool&);
			reinterpret_cast<_GetAnimationVariableBool>(vtbl[0x12])(holder, s_isBlocking, isBlocking);

			int numTrue = static_cast<int>(isBlocking);
			int numFalse = static_cast<int>(!isBlocking);
			for (int i = kNumPrevIsBlocking - 1; i >= 1; --i)
			{
				s_prevIsBlocking[i] = s_prevIsBlocking[i - 1];
				if (s_prevIsBlocking[i]) ++numTrue; else ++numFalse;
			}
			s_prevIsBlocking[0] = isBlocking;
			return numTrue >= numFalse;
		}

		// Identical to GetIsBlockingMode but backed by the 2H driver's own ring buffer, so the shield and
		// 2H block drivers never corrupt each other's parry-dip smoothing.
		bool GetIsBlockingMode2H(Actor* actor)
		{
			static BSFixedString s_isBlocking("IsBlocking");
			bool isBlocking = false;
			IAnimationGraphManagerHolder* holder = &actor->animGraphHolder;
			UInt64* vtbl = *reinterpret_cast<UInt64**>(holder);
			typedef bool(*_GetAnimationVariableBool)(IAnimationGraphManagerHolder*, const BSFixedString&, bool&);
			reinterpret_cast<_GetAnimationVariableBool>(vtbl[0x12])(holder, s_isBlocking, isBlocking);

			int numTrue = static_cast<int>(isBlocking);
			int numFalse = static_cast<int>(!isBlocking);
			for (int i = kNumPrevIsBlocking - 1; i >= 1; --i)
			{
				s_2hPrevIsBlocking[i] = s_2hPrevIsBlocking[i - 1];
				if (s_2hPrevIsBlocking[i]) ++numTrue; else ++numFalse;
			}
			s_2hPrevIsBlocking[0] = isBlocking;
			return numTrue >= numFalse;
		}


		// The engine's AUTHORITATIVE block flag (actorState.flags08 bit 8) - this is what actually gates
		// damage mitigation, set by the game when a real block (1H exclusive / 2H / shield) is active.
		// The "IsBlocking" graph variable can read true without this being set, which is exactly why
		// forcing the graph variable did nothing. Borrowed from DualWieldBlockVR's IsBlockingInternal.
		constexpr UInt32 kInternalBlockBit = 1u << 8;

		bool GetIsBlockingInternal(Actor* actor)
		{
			return actor && (actor->actorState.flags08 & kInternalBlockBit) != 0;
		}

		// Directly set/clear the authoritative internal block flag. The engine refuses to set it while
		// dual-wielding, so for that combination we force it ourselves every frame.
		void SetInternalBlockFlag(Actor* actor, bool value)
		{
			if (!actor)
			{
				return;
			}
			if (value)
			{
				actor->actorState.flags08 |= kInternalBlockBit;
			}
			else
			{
				actor->actorState.flags08 &= ~kInternalBlockBit;
			}
		}

		// Papyrus-style setter for an animation-graph variable - used to hold the "IsBlocking" graph
		// variable on every frame for the dual-wield case (keeps the block animation up, no flicker).
		typedef void(*_SetAnimationVariableBool)(VMClassRegistry*, UInt64, TESObjectREFR*, BSFixedString*, bool);
		RelocAddr<_SetAnimationVariableBool> sub_SetAnimationVariableBool(0x9D1AF0);

		void SetPlayerGraphBool(Actor* actor, const char* varName, bool value)
		{
			TESObjectREFR* ref = DYNAMIC_CAST(actor, Actor, TESObjectREFR);
			VMClassRegistry* registry = (*g_skyrimVM) ? (*g_skyrimVM)->GetClassRegistry() : nullptr;
			if (ref && registry)
			{
				BSFixedString v(varName);
				sub_SetAnimationVariableBool(registry, 0, ref, &v, value);
			}
		}

		// True when the OFF hand currently holds a real weapon. The engine then treats main-hand proxy
		// shield + off-hand weapon as DUAL-WIELDING and (vanilla) won't sustain a block - so we follow
		// DualWieldBlockVR's approach for this combination.
		bool OffHandHasRealWeapon(Actor* actor)
		{
			if (!actor)
			{
				return false;
			}
			const bool offHandIsLeftSlot = !IsMainHandLeftGameHand();
			TESForm* offForm = actor->GetEquippedObject(offHandIsLeftSlot);
			return offForm && DYNAMIC_CAST(offForm, TESForm, TESObjectWEAP) != nullptr;
		}

		// Drives the real block state to match our detected stance. blockStart/blockStop fire once on
		// the edges of our desired stance, so a held stance is a single persistent block rather than a
		// repeating start/stop (raise/lower) cycle.
		void DrivePhysicalBlock(Actor* player, bool wantBlock)
		{
			const bool target = wantBlock && player->actorState.IsWeaponDrawn();
			// Called every frame to keep the majority-smoothing ring buffer rolling (drives logging).
			const bool isBlocking = GetIsBlockingMode(player);
			const bool internalBlockingBefore = GetIsBlockingInternal(player);

			static BSFixedString s_blockStart("blockStart");
			static BSFixedString s_blockStop("blockStop");

			// Our proxy shield is a WEAPON-type stand-in, so the engine never reliably SUSTAINS a block
			// for it: a lone shield's weapon-block gets cancelled by controller motion, and a dual-wield
			// block is refused outright. Relying on the engine to hold it - and re-firing blockStart each
			// time IsBlocking read false - is exactly what made the shield-raise animation cycle. So while
			// the shield is in the block pose we FORCE the block every frame instead: pin the authoritative
			// internal block flag (real damage mitigation) AND the IsBlocking graph variable (animation),
			// firing blockStart ONCE for the initial raise so the pose is a single, constant block with no
			// flicker. Leaving the pose (or sheathing) releases it exactly once.
			if (target)
			{
				if (!s_dualBlockForced)
				{
					NotifyPlayerAnimGraph(player, s_blockStart);
					s_dualBlockForced = true;
					s_lastBlockForceLog = std::chrono::steady_clock::now();
					LOG_INFO("Weapon Unlocked VR: [block] ENTER pose -> hold block (engineInternalWas=%d)", internalBlockingBefore ? 1 : 0);
				}

				// Held at 1 every frame - the engine keeps trying to clear these, so we keep setting.
				SetInternalBlockFlag(player, true);
				SetPlayerGraphBool(player, "IsBlocking", true);

				const auto nowT = std::chrono::steady_clock::now();
				if (nowT - s_lastBlockForceLog >= std::chrono::seconds(1))
				{
					s_lastBlockForceLog = nowT;
					LOG_INFO("Weapon Unlocked VR: [block] HOLD (engineInternalBeforeForce=%d graphIsBlocking=%d)",
						internalBlockingBefore ? 1 : 0, isBlocking ? 1 : 0);
				}
			}
			else if (s_dualBlockForced)
			{
				SetInternalBlockFlag(player, false);
				SetPlayerGraphBool(player, "IsBlocking", false);
				NotifyPlayerAnimGraph(player, s_blockStop);
				s_dualBlockForced = false;
				LOG_INFO("Weapon Unlocked VR: [block] LEAVE pose -> released block");
			}

			s_blockMissFrames = 0;
			s_blockTargetPrev = target;
		}

		// World-space direction of a node's local axis (0=X, 1=Y, 2=Z): column 'axis' of its
		// world rotation matrix.
		NiPoint3 NodeAxisWorld(const NiMatrix33& rot, int axis)
		{
			if (axis < 0 || axis > 2)
			{
				axis = 1;
			}
			return NiPoint3(rot.data[0][axis], rot.data[1][axis], rot.data[2][axis]);
		}

		NiAVObject* GetPlayerVRNode(PlayerCharacter* player, UInt32 nodeIdx)
		{
			if (!player)
			{
				return nullptr;
			}
			return player->nodeList[nodeIdx];
		}

		// Horizontal (XY-plane) component of v, normalized. Returns false if degenerate.
		bool HorizontalUnit(const NiPoint3& v, NiPoint3& out)
		{
			NiPoint3 h(v.x, v.y, 0.0f);
			const float len = magnitude(h);
			if (len < 0.0001f)
			{
				return false;
			}
			out = h / len;
			return true;
		}

		struct BlockingStanceMetrics
		{
			bool valid = false;
			float forwardDist = 0.0f;
			float verticalDist = 0.0f;
			float facing = 0.0f;
			float axisDotX = 0.0f;
			float axisDotY = 0.0f;
			float axisDotZ = 0.0f;
		};

		BlockingStanceMetrics ComputeBlockingStanceMetricsForNode(
			PlayerCharacter* player,
			NiAVObject* weaponNode,
			bool useDualWieldFaceAxis)
		{
			BlockingStanceMetrics m;

			NiAVObject* hmd = GetPlayerVRNode(player, PlayerCharacter::kNode_HmdNode);
			if (!hmd || !weaponNode)
			{
				return m;
			}

			// Look direction (horizontal): the HMD node's local +Y axis.
			NiPoint3 forward;
			if (!HorizontalUnit(NodeAxisWorld(hmd->m_worldTransform.rot, 1), forward))
			{
				return m;
			}

			// How far in front of / above the head the shield is held.
			const NiPoint3 delta = weaponNode->m_worldTransform.pos - hmd->m_worldTransform.pos;
			const NiPoint3 deltaH(delta.x, delta.y, 0.0f);
			m.forwardDist = dot(deltaH, forward);
			m.verticalDist = std::fabs(delta.z);

			// Shield face normal (chosen local axis of the held weapon node), horizontal-projected.
			// With a real weapon in the OFF hand the engine holds the main-hand proxy rotated (~90 deg),
			// so the forward-facing axis is a DIFFERENT axis than the single-hand case. Use the dual-wield
			// overrides for the stance detection only (no visual change) when an off-hand weapon present.
			int useFaceAxis = blockFaceAxis;
			int useFaceSign = blockFaceAxisSign;
			if (useDualWieldFaceAxis)
			{
				if (blockFaceAxisDualWield >= 0)
				{
					useFaceAxis = blockFaceAxisDualWield;
				}
				if (blockFaceAxisSignDualWield != 0)
				{
					useFaceSign = blockFaceAxisSignDualWield;
				}
			}

			NiPoint3 faceAxis = NodeAxisWorld(weaponNode->m_worldTransform.rot, useFaceAxis);
			if (useFaceSign < 0)
			{
				faceAxis = -faceAxis;
			}
			NiPoint3 faceUnit;
			m.facing = HorizontalUnit(faceAxis, faceUnit) ? dot(faceUnit, forward) : 0.0f;

			auto horizDot = [&](int a) -> float {
				NiPoint3 u;
				return HorizontalUnit(NodeAxisWorld(weaponNode->m_worldTransform.rot, a), u) ? dot(u, forward) : 0.0f;
			};
			m.axisDotX = horizDot(0);
			m.axisDotY = horizDot(1);
			m.axisDotZ = horizDot(2);

			m.valid = true;
			return m;
		}

		BlockingStanceMetrics ComputeBlockingStanceMetrics(PlayerCharacter* player)
		{
			const bool mainHandIsLeft = IsMainHandLeftGameHand();
			const UInt32 weaponNodeIdx = mainHandIsLeft
				? PlayerCharacter::kNode_LeftMeleeWeaponOffsetNode
				: PlayerCharacter::kNode_RightMeleeWeaponOffsetNode;
			NiAVObject* weaponNode = GetPlayerVRNode(player, weaponNodeIdx);
			return ComputeBlockingStanceMetricsForNode(player, weaponNode, OffHandHasRealWeapon(player));
		}

		BlockingStanceMetrics ComputeOffHandRealShieldBlockingMetrics(PlayerCharacter* player)
		{
			const bool offHandIsLeft = !IsMainHandLeftGameHand();
			UInt32 nodeIdx = offHandIsLeft
				? PlayerCharacter::kNode_LeftShieldOffsetNode
				: PlayerCharacter::kNode_RightShieldOffsetNode;
			NiAVObject* shieldNode = GetPlayerVRNode(player, nodeIdx);
			if (!shieldNode)
			{
				nodeIdx = offHandIsLeft
					? PlayerCharacter::kNode_LeftMeleeWeaponOffsetNode
					: PlayerCharacter::kNode_RightMeleeWeaponOffsetNode;
				shieldNode = GetPlayerVRNode(player, nodeIdx);
			}
			return ComputeBlockingStanceMetricsForNode(player, shieldNode, false);
		}

		void PollOffHandRealShieldBlockingStance()
		{
			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			if (player->IsDead(1))
			{
				if (s_inOffHandRealShieldBlockingStance)
				{
					s_inOffHandRealShieldBlockingStance = false;
					s_offHandRealShieldBlockStanceStableCount = 0;
				}
				DisarmOffHandShieldMainHandManualCastImpl();
				return;
			}

			// Main-hand proxy shield uses its own block poll + off-hand manual casting.
			if (s_activeShieldFormId != 0)
			{
				if (s_inOffHandRealShieldBlockingStance)
				{
					s_inOffHandRealShieldBlockingStance = false;
					s_offHandRealShieldBlockStanceStableCount = 0;
				}
				return;
			}

			if (!OffHandHasRealShield(player))
			{
				if (s_inOffHandRealShieldBlockingStance)
				{
					s_inOffHandRealShieldBlockingStance = false;
					s_offHandRealShieldBlockStanceStableCount = 0;
					LOG_INFO("Weapon Unlocked VR: [block+spell] off-hand shield gone, no longer blocking");
				}
				return;
			}

			const bool spellComboArmEligible = OffHandShieldMainHandManualCastArmEligibleImpl(player);

			// Only track blocking stance when the main hand's last occupant was a spell (never weapons).
			if (!spellComboArmEligible && !s_offHandShieldMainManualCastArmed)
			{
				if (s_inOffHandRealShieldBlockingStance)
				{
					s_inOffHandRealShieldBlockingStance = false;
					s_offHandRealShieldBlockStanceStableCount = 0;
				}
				return;
			}

			const BlockingStanceMetrics m = ComputeOffHandRealShieldBlockingMetrics(player);
			if (!m.valid)
			{
				return;
			}

			bool poseDesired;
			if (s_inOffHandRealShieldBlockingStance)
			{
				const bool stillForward = m.facing >= blockExitFaceThreshold;
				const bool stillHeldOut = m.forwardDist >= blockExitForwardDistance;
				const bool stillRaised = m.verticalDist <= blockExitVerticalDistance;
				poseDesired = stillForward && stillHeldOut && stillRaised;
			}
			else
			{
				const bool held = (m.forwardDist >= blockMinForwardDistance) && (m.verticalDist <= blockMaxVerticalDistance);
				const bool faceForward = m.facing >= blockFaceForwardThreshold;
				poseDesired = held && faceForward;
			}

			// Real off-hand shields use vanilla blocking; the engine's IsBlocking may latch before our
			// VR pose thresholds do (shield node axis differs from the main-hand proxy). Accept either.
			const bool engineBlocking = GetIsBlockingMode(player) && player->actorState.IsWeaponDrawn();
			const bool desired = poseDesired || engineBlocking;

			if (blockStanceDebug != 0)
			{
				const auto nowT = std::chrono::steady_clock::now();
				if (nowT - s_lastBlockDebugLog >= std::chrono::seconds(3))
				{
					s_lastBlockDebugLog = nowT;
					_MESSAGE(
						"Weapon Unlocked VR: [block+spell] off-shield fwdDist=%.1f vert=%.1f facing=%.2f | inStance=%d desired=%d",
						m.forwardDist, m.verticalDist, m.facing,
						s_inOffHandRealShieldBlockingStance ? 1 : 0, desired ? 1 : 0);
				}
			}

			if (desired == s_inOffHandRealShieldBlockingStance)
			{
				s_offHandRealShieldBlockStanceStableCount = 0;
				return;
			}

			const int needed = blockStanceStabilityFrames > 0 ? blockStanceStabilityFrames : 1;
			if (++s_offHandRealShieldBlockStanceStableCount < needed)
			{
				return;
			}

			s_offHandRealShieldBlockStanceStableCount = 0;
			s_inOffHandRealShieldBlockingStance = desired;

			if (desired)
			{
				LOG_INFO("Weapon Unlocked VR: [block+spell] off-hand shield blocking stance entered");
				if (!s_offHandShieldMainManualCastArmed && spellComboArmEligible)
				{
					s_offHandShieldMainManualCastArmed = true;
					LOG_INFO("Weapon Unlocked VR: [block+spell] off-hand shield block -> manual main-hand casting armed");
				}
			}
			else
			{
				LOG_INFO("Weapon Unlocked VR: [block+spell] off-hand shield blocking stance ended");
			}
		}

		void PollBlockingStance()
		{
			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			// Never hold a block while the player is dead - drop it immediately and clear the stance so a
			// block that was up at the moment of death doesn't stick to the corpse / ragdoll.
			if (player->IsDead(1))
			{
				if (s_inBlockingStance)
				{
					s_inBlockingStance = false;
					s_blockStanceStableCount = 0;
				}
				DisarmProxyShieldOffHandManualCastImpl();
				DisarmOffHandShieldMainHandManualCastImpl();
				DrivePhysicalBlock(player, false);
				return;
			}

			// Only meaningful while the proxy weapon-shield is the active main-hand item.
			if (s_activeShieldFormId == 0)
			{
				if (s_inBlockingStance)
				{
					s_inBlockingStance = false;
					s_blockStanceStableCount = 0;
					LOG_INFO("Weapon Unlocked VR: shield no longer facing forward, no longer in a blocking stance");
				}
				DisarmProxyShieldOffHandManualCastImpl();
				DrivePhysicalBlock(player, false);
				return;
			}

			DisarmOffHandShieldMainHandManualCastImpl();

			const bool spellComboEligible = ProxyShieldOffHandManualCastEligibleImpl(player);

			const BlockingStanceMetrics m = ComputeBlockingStanceMetrics(player);
			if (!m.valid)
			{
				DrivePhysicalBlock(player, s_inBlockingStance);
				return;
			}

			// Hysteresis: strict conditions to ENTER, loose ones to REMAIN. The stance only drops
			// once the shield is drastically off-forward AND/OR pulled back toward the player's side,
			// so small wobbles while holding it up don't toggle it.
			bool desired;
			if (s_inBlockingStance)
			{
				// Loose: stay in the stance unless the shield is turned drastically off-forward,
				// pulled right back, or dropped down toward the hip.
				const bool stillForward = m.facing >= blockExitFaceThreshold;
				const bool stillHeldOut = m.forwardDist >= blockExitForwardDistance;
				const bool stillRaised = m.verticalDist <= blockExitVerticalDistance;
				desired = stillForward && stillHeldOut && stillRaised;
			}
			else
			{
				const bool held = (m.forwardDist >= blockMinForwardDistance) && (m.verticalDist <= blockMaxVerticalDistance);
				const bool faceForward = m.facing >= blockFaceForwardThreshold;
				desired = held && faceForward;
			}

			if (blockStanceDebug != 0)
			{
				// Throttle to ~once every 3 seconds so the per-frame spam doesn't bury the
				// actual enter/leave transition lines.
				const auto nowT = std::chrono::steady_clock::now();
				if (nowT - s_lastBlockDebugLog >= std::chrono::seconds(3))
				{
					s_lastBlockDebugLog = nowT;
					_MESSAGE(
						"Weapon Unlocked VR: [block] fwdDist=%.1f vert=%.1f facing=%.2f | weaponAxisDot X=%.2f Y=%.2f Z=%.2f | inStance=%d desired=%d",
						m.forwardDist, m.verticalDist, m.facing,
						m.axisDotX, m.axisDotY, m.axisDotZ,
						s_inBlockingStance ? 1 : 0, desired ? 1 : 0);
				}
			}

			if (desired == s_inBlockingStance)
			{
				s_blockStanceStableCount = 0;
				DrivePhysicalBlock(player, s_inBlockingStance);
				return;
			}

			// Require the new state to persist for a few frames to ride out VR tracking jitter.
			const int needed = blockStanceStabilityFrames > 0 ? blockStanceStabilityFrames : 1;
			if (++s_blockStanceStableCount < needed)
			{
				DrivePhysicalBlock(player, s_inBlockingStance);
				return;
			}

			s_blockStanceStableCount = 0;
			s_inBlockingStance = desired;

			if (desired)
			{
				LOG_INFO("Weapon Unlocked VR: shield facing forward in blocking stance");
				if (!s_proxyShieldOffManualCastArmed && spellComboEligible)
				{
					s_proxyShieldOffManualCastArmed = true;
					LOG_INFO("Weapon Unlocked VR: [block+spell] proxy shield block -> manual off-hand casting armed");
				}
			}
			else
			{
				LOG_INFO("Weapon Unlocked VR: shield no longer facing forward, no longer in a blocking stance");
			}

			DrivePhysicalBlock(player, s_inBlockingStance);
		}

		// Drives the real block to match the detected 2H stance, following DualWieldBlockVR's mechanism
		// EXACTLY: the block is applied purely with blockStart/blockStop animation-graph events, with a
		// cooldown between attempts and no forcing of the internal flag or IsBlocking graph variable.
		// blockStart only fires when not already blocking (never restarts the raise mid-block), and
		// blockStop only fires when currently blocking. The engine then maintains the block on its own
		// for as long as the pose is held - provided fMeleeLinearVelocityThreshold_Blocking lets a moving
		// weapon block (set in ApplyMeleeBlockingVelocityThreshold).
		void Drive2HBlock(Actor* player, bool wantBlock)
		{
			if (!player)
			{
				return;
			}

			// Tick down the start/stop cooldowns every frame (DWBVR decrements these each Update()).
			if (s_2hBlockStartCooldown > 0) --s_2hBlockStartCooldown;
			if (s_2hBlockStopCooldown > 0) --s_2hBlockStopCooldown;

			static BSFixedString s_blockStart("blockStart");
			static BSFixedString s_blockStop("blockStop");

			const bool target = wantBlock && player->actorState.IsWeaponDrawn();
			// Majority-smoothed read of the engine's own IsBlocking (called every frame to keep the ring
			// buffer rolling; smoothing hides the single-frame dip when a hit is parried).
			const bool isBlocking = GetIsBlockingMode2H(player);

			if (target)
			{
				// In the pose: start a block if the engine isn't already blocking, throttled by cooldown.
				if (!isBlocking && s_2hBlockStartCooldown <= 0)
				{
					NotifyPlayerAnimGraph(player, s_blockStart);
					s_2hBlockStartCooldown = k2HBlockCooldownFrames;
				}
			}
			else
			{
				// Out of the pose (or weapon sheathed): drop the block if one is up, throttled by cooldown.
				if (isBlocking && s_2hBlockStopCooldown <= 0)
				{
					NotifyPlayerAnimGraph(player, s_blockStop);
					s_2hBlockStopCooldown = k2HBlockCooldownFrames;
				}
			}
		}

		// Detects the two-handed blocking stance: one of our 2H proxy weapons (greatsword/warhammer/
		// battleaxe) held out in front of the player at a diagonal angle - the blade running semi
		// horizontal/vertical, like one stroke of an X - and drives a real block while it is held
		// (released the moment the stance ends). Tunable via the [TwoHandedBlockingStance] INI section.
		void Poll2HWeaponBlockingStance()
		{
			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			// Death guard: never hold a block on a dead/dying player - drop it immediately and clear the
			// stance so a block that was up at the moment of death doesn't stick to the corpse/ragdoll.
			if (player->IsDead(1))
			{
				if (s_in2HBlockingStance)
				{
					s_in2HBlockingStance = false;
					s_2hBlockStanceStableCount = 0;
					LOG_INFO("Weapon Unlocked VR: 2H weapon block released (player died)");
				}
				Drive2HBlock(player, false);
				return;
			}

			// One of our managed 2H proxy weapons must be held in EITHER hand. The proxy can be equipped
			// to the main hand OR the off hand depending on which hand initiated the equip, so we check
			// both game slots and track whichever hand actually holds it.
			TESForm* leftObj = player->GetEquippedObject(true);   // left game slot
			TESForm* rightObj = player->GetEquippedObject(false); // right game slot
			const bool leftIs2HProxy = (leftObj && IsManaged2HProxyForm(leftObj->formID));
			const bool rightIs2HProxy = (rightObj && IsManaged2HProxyForm(rightObj->formID));
			if (!leftIs2HProxy && !rightIs2HProxy)
			{
				if (s_in2HBlockingStance)
				{
					s_in2HBlockingStance = false;
					s_2hBlockStanceStableCount = 0;
					LOG_INFO("Weapon Unlocked VR: 2H weapon no longer in blocking stance (no 2H proxy equipped)");
				}
				Drive2HBlock(player, false);
				return;
			}

			// Prefer the hand that actually holds the proxy (if both somehow do, the main hand wins).
			const bool mainHandIsLeftSlot = IsMainHandLeftGameHand();
			bool proxyInLeftSlot;
			if (leftIs2HProxy && rightIs2HProxy)
			{
				proxyInLeftSlot = mainHandIsLeftSlot;
			}
			else
			{
				proxyInLeftSlot = leftIs2HProxy;
			}

			NiAVObject* hmd = GetPlayerVRNode(player, PlayerCharacter::kNode_HmdNode);
			const UInt32 weaponNodeIdx = proxyInLeftSlot
				? PlayerCharacter::kNode_LeftMeleeWeaponOffsetNode
				: PlayerCharacter::kNode_RightMeleeWeaponOffsetNode;
			NiAVObject* weaponNode = GetPlayerVRNode(player, weaponNodeIdx);
			if (!hmd || !weaponNode)
			{
				Drive2HBlock(player, s_in2HBlockingStance);
				return;
			}

			// Head forward on the horizontal plane.
			NiPoint3 headForward;
			if (!HorizontalUnit(NodeAxisWorld(hmd->m_worldTransform.rot, 1), headForward))
			{
				Drive2HBlock(player, s_in2HBlockingStance);
				return;
			}

			// Weapon position relative to the head: how far out in front, sideways, and up/down.
			const NiPoint3 delta = weaponNode->m_worldTransform.pos - hmd->m_worldTransform.pos;
			const NiPoint3 deltaH(delta.x, delta.y, 0.0f);
			const float forwardDist = dot(deltaH, headForward);
			const float verticalDist = std::fabs(delta.z);
			const float horizontalDist = magnitude(deltaH);

			NiPoint3 headRight = crossProduct(headForward, NiPoint3(0.0f, 0.0f, 1.0f));
			const float headRightLen = magnitude(headRight);
			float lateralDist = 0.0f;
			float extensionAlignment = 0.0f;
			if (headRightLen > 0.0001f)
			{
				headRight = headRight / headRightLen;
				lateralDist = std::fabs(dot(deltaH, headRight));
			}
			if (horizontalDist > 0.0001f && forwardDist > 0.0f)
			{
				// 1 = held straight out in front, 0 = held directly to the side (or behind).
				extensionAlignment = forwardDist / horizontalDist;
			}

			// Blade long-axis tilt: 0 = blade flat/horizontal, 1 = blade straight up or down. A diagonal
			// "X" stroke sits in between (the tunable TiltMin..TiltMax band). This is the ABSOLUTE
			// vertical component, so BOTH diagonals ("/" and "\", tip-up or tip-down) yield the same
			// value - either stroke of the X registers identically.
			const NiPoint3 blade = NodeAxisWorld(weaponNode->m_worldTransform.rot, twoHandedBladeAxis);
			const float bladeLen = magnitude(blade);
			const float bladeTilt = (bladeLen > 0.0001f) ? std::fabs(blade.z / bladeLen) : 0.0f;

			// Hysteresis: strict to ENTER, loose to REMAIN, same as the shield stance.
			bool desired;
			if (s_in2HBlockingStance)
			{
				desired = (forwardDist >= twoHandedBlockExitForwardDistance)
					&& (verticalDist <= twoHandedBlockExitVerticalDistance)
					&& (extensionAlignment >= twoHandedBlockExitExtensionAlignment)
					&& (lateralDist <= twoHandedBlockExitMaxLateralDistance)
					&& (bladeTilt >= twoHandedBlockExitTiltMin)
					&& (bladeTilt <= twoHandedBlockExitTiltMax);
			}
			else
			{
				desired = (forwardDist >= twoHandedBlockMinForwardDistance)
					&& (verticalDist <= twoHandedBlockMaxVerticalDistance)
					&& (extensionAlignment >= twoHandedBlockMinExtensionAlignment)
					&& (lateralDist <= twoHandedBlockMaxLateralDistance)
					&& (bladeTilt >= twoHandedBlockTiltMin)
					&& (bladeTilt <= twoHandedBlockTiltMax);
			}

			if (blockStanceDebug != 0)
			{
				const auto nowT = std::chrono::steady_clock::now();
				if (nowT - s_last2HBlockDebugLog >= std::chrono::seconds(3))
				{
					s_last2HBlockDebugLog = nowT;
					_MESSAGE(
						"Weapon Unlocked VR: [2h-block] fwdDist=%.1f lateral=%.1f vert=%.1f extend=%.2f bladeTilt=%.2f | inStance=%d desired=%d",
						forwardDist, lateralDist, verticalDist, extensionAlignment, bladeTilt,
						s_in2HBlockingStance ? 1 : 0, desired ? 1 : 0);
				}
			}

			if (desired == s_in2HBlockingStance)
			{
				s_2hBlockStanceStableCount = 0;
				Drive2HBlock(player, s_in2HBlockingStance);
				return;
			}

			const int needed = blockStanceStabilityFrames > 0 ? blockStanceStabilityFrames : 1;
			if (++s_2hBlockStanceStableCount < needed)
			{
				Drive2HBlock(player, s_in2HBlockingStance);
				return;
			}

			s_2hBlockStanceStableCount = 0;
			s_in2HBlockingStance = desired;

			if (desired)
			{
				LOG_INFO("Weapon Unlocked VR: 2H weapon held diagonally out front - in 2H blocking stance");
			}
			else
			{
				LOG_INFO("Weapon Unlocked VR: 2H weapon no longer in blocking stance");
			}

			Drive2HBlock(player, s_in2HBlockingStance);
		}

		// Runs the conversion for a shield equipped from a menu, but only once the menu has closed and
		// the game is unpaused (this fires on a live physics frame, so the proxy 3D rebuild/reparent
		// works exactly like the spellwheel path instead of being lost to the paused menu).
		void ProcessPendingMenuEquip()
		{
			if (!s_pendingMenuEquip)
			{
				return;
			}
			if (IsEquipMenuOpen())
			{
				return;
			}

			PlayerCharacter* player = *g_thePlayer;
			TESForm* armorForm = LookupFormByID(s_pendingMenuArmorFormId);
			const std::string model = s_pendingMenuModelPath;
			const std::string name = s_pendingMenuName;

			s_pendingMenuEquip = false;
			s_pendingMenuArmorFormId = 0;
			s_pendingMenuModelPath.clear();
			s_pendingMenuName.clear();

			if (!player || !armorForm)
			{
				return;
			}

			LOG_INFO("Weapon Unlocked VR: [inv] menu closed; converting queued main-hand shield %08X", armorForm->formID);
			ScheduleUnequipShieldFromOffHand(player, armorForm, model, name);
		}

		// Runs the most recently requested shield equip that arrived while another conversion was in
		// flight (rapid shield cycling). Conversions are strictly serialized so their equip/unequip
		// churn and inventory swaps never overlap, which is what used to freeze the engine.
		void ProcessPendingShieldEquip()
		{
			// Failsafe: never let the conversion lock get permanently stuck if some task exited on a
			// path we did not cover - if it has been held unreasonably long, force-release it.
			if (s_conversionInProgress)
			{
				const auto heldMs = std::chrono::duration_cast<std::chrono::milliseconds>(
					std::chrono::steady_clock::now() - s_conversionStartTime).count();
				if (heldMs > 4000)
				{
					LOG_INFO("Weapon Unlocked VR: [inv] conversion lock held %lld ms - force-releasing (failsafe)", static_cast<long long>(heldMs));
					s_conversionInProgress = false;
				}
			}

			if (s_conversionInProgress || !s_pendingShieldEquip)
			{
				return;
			}
			// Menu-initiated equips have their own deferral path; don't double-handle.
			if (IsEquipMenuOpen())
			{
				return;
			}

			PlayerCharacter* player = *g_thePlayer;
			TESForm* armorForm = LookupFormByID(s_pendingShieldFormId);
			const std::string model = s_pendingShieldModel;
			const std::string name = s_pendingShieldName;

			s_pendingShieldEquip = false;
			s_pendingShieldFormId = 0;
			s_pendingShieldModel.clear();
			s_pendingShieldName.clear();

			if (!player || !armorForm)
			{
				return;
			}

			LOG_INFO("Weapon Unlocked VR: [inv] running queued main-hand shield %08X", armorForm->formID);
			ScheduleUnequipShieldFromOffHand(player, armorForm, model, name);
		}

		// Keeps HIGGS weapon collision OFF for the proxy shield's (main) hand the whole time it is
		// equipped, and restores it once the proxy is gone. The proxy is a WEAPON whose mesh is a
		// shield; feeding that shield geometry to HIGGS weapon collision can drive havok into an
		// infinite solve and hard-freeze the game. It is worst when switching shields, where the
		// engine briefly leaves an orphaned shield mesh on the WEAPON node - if HIGGS runs weapon
		// collision on it before our orphan cleanup, havok loops on it and locks up. Disabling weapon
		// collision for that hand for the proxy's entire lifetime removes the freeze at its physics
		// root, independent of orphan-cleanup timing. HIGGS re-applies weapon collision every physics
		// step, so we re-assert the disable every frame while the proxy is active.
		void UpdateProxyWeaponCollision()
		{
			if (!higgsInterface)
			{
				return;
			}

			if (s_activeShieldFormId != 0)
			{
				const bool mainHandVRisLeft = GameHandToVRController(IsMainHandLeftGameHand());
				s_proxyCollisionHandIsLeft = mainHandVRisLeft;

				// Settle window has elapsed and collision was already turned back on - leave it on
				// (HIGGS keeps weapon collision enabled by default once we stop forcing it off).
				if (s_collisionReenabledForActiveShield)
				{
					return;
				}

				// Still settling: keep HIGGS weapon collision OFF for the proxy hand (re-assert every
				// frame because HIGGS re-applies it each physics step).
				if (!higgsInterface->IsWeaponCollisionDisabled(mainHandVRisLeft))
				{
					higgsInterface->DisableWeaponCollision(mainHandVRisLeft);
				}
				s_proxyWeaponCollisionDisabled = true;

				// Only start counting the settle frames once the model swap / reparent cycles are
				// done (reparent no longer pending), so the 120 frames are measured from a stable mesh.
				if (!s_reparentPending)
				{
					if (s_collisionReenableFramesLeft > 0)
					{
						--s_collisionReenableFramesLeft;
					}

					if (s_collisionReenableFramesLeft <= 0)
					{
						higgsInterface->EnableWeaponCollision(mainHandVRisLeft);
						s_proxyWeaponCollisionDisabled = false;
						s_collisionReenabledForActiveShield = true;
						LOG_INFO("Weapon Unlocked VR: [collision] re-enabled HIGGS weapon collision for proxy hand (settled, %d frames after reparent)", shieldCollisionReenableFrames);
						EquipTrace("collision: HIGGS weapon collision RE-ENABLED (VR %s hand) %d frames after reparent", mainHandVRisLeft ? "LEFT" : "RIGHT", shieldCollisionReenableFrames);
					}
				}
				return;
			}

			// Proxy no longer active - restore collision for the hand we disabled it on and re-arm
			// the settle countdown for the next shield equip.
			if (s_proxyWeaponCollisionDisabled)
			{
				higgsInterface->EnableWeaponCollision(s_proxyCollisionHandIsLeft);
				s_proxyWeaponCollisionDisabled = false;
			}
			s_collisionReenabledForActiveShield = false;
			s_collisionReenableFramesLeft = shieldCollisionReenableFrames;
		}

		// True for a two-handed melee weapon (greatsword/battleaxe/warhammer). These occupy both hand
		// slots, so they're never a legitimate one-handed off-hand companion to a shield.
		bool IsTwoHandedMeleeWeapon(TESForm* form)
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
			switch (weapon->gameData.type)
			{
			case TESObjectWEAP::GameData::kType_TwoHandSword:
			case TESObjectWEAP::GameData::kType_2HS:
			case TESObjectWEAP::GameData::kType_TwoHandAxe:
			case TESObjectWEAP::GameData::kType_2HA:
				return true;
			default:
				return false;
			}
		}

		// Continuously remembers the weapon OR spell currently held in the off hand. The off-hand
		// slot is the opposite of the main hand (constant, decided by left-handed mode). We never
		// clear the cache when the slot empties, so it holds the LAST thing that was in the off hand.
		void UpdateLastMainHandOccupant()
		{
			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			const bool mainHandIsLeftSlot = IsMainHandLeftGameHand();

			SpellItem* mainHandSpell = mainHandIsLeftSlot ? player->leftHandSpell : player->rightHandSpell;
			if (mainHandSpell)
			{
				s_lastMainHandSpellFormId = mainHandSpell->formID;
				s_lastMainHandOccupantIsSpell = true;
				return;
			}

			TESForm* mainHandForm = player->GetEquippedObject(mainHandIsLeftSlot);
			if (mainHandForm && mainHandForm->formType == kFormType_Weapon)
			{
				// Off-hand 2H proxies (and our main-hand proxy shield) can mirror into the opposite
				// slot; that must not clear spell tracking while manual casting stays armed.
				if (mainHandForm->formID == GetProxyWeaponFormId() || IsManaged2HProxyForm(mainHandForm->formID))
				{
					return;
				}

				if (!IsTwoHandedMeleeWeapon(mainHandForm))
				{
					s_lastMainHandOccupantIsSpell = false;
					s_lastMainHandSpellFormId = 0;
				}
				return;
			}

			// Main hand empty - the readied spell was unequipped.
			s_lastMainHandOccupantIsSpell = false;
			s_lastMainHandSpellFormId = 0;
		}

		void UpdateLastOffHandWeapon()
		{
			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			const bool offHandIsLeftSlot = !IsMainHandLeftGameHand();

			// A hand spell takes precedence - it's stored separately from the weapon/armor object and
			// reflects the most recent equip when the player has a spell readied in the off hand.
			SpellItem* offHandSpell = offHandIsLeftSlot ? player->leftHandSpell : player->rightHandSpell;
			if (offHandSpell)
			{
				s_lastOffHandWeaponFormId = offHandSpell->formID;
				s_lastOffHandIsSpell = true;
				s_lastOffHandWasProxy = false;
				const char* nm = offHandSpell->fullName.GetName();
				s_lastOffHandWeaponName = (nm && nm[0] != '\0') ? nm : std::string();
				return;
			}

			TESForm* offHandForm = player->GetEquippedObject(offHandIsLeftSlot);
			if (!offHandForm || offHandForm->formType != kFormType_Weapon)
			{
				return;
			}

			// Our own proxy shield - it lives in the main hand, but guard against handedness edge
			// cases. Record that a proxy occupied the off hand so the combo restore won't clobber it.
			if (offHandForm->formID == GetProxyWeaponFormId())
			{
				s_lastOffHandWasProxy = true;
				return;
			}

			// A managed 2H weapon proxy in the off hand (off-hand greatsword/warhammer/battleaxe).
			// Record that a proxy occupied the off hand; never cache it as the one-handed companion.
			if (IsManaged2HProxyForm(offHandForm->formID))
			{
				s_lastOffHandWasProxy = true;
				return;
			}

			// Never cache a real two-handed weapon as the off-hand companion. A 2H weapon occupies BOTH
			// hand slots, so it reads as "in the off hand" here even though it's a main-hand weapon. If
			// we cached it, equipping a shield later would re-equip it into a hand, where it grabs both
			// hands again, displaces the shield proxy, and loops endlessly. Only real one-handed
			// weapons/spells are valid shield companions.
			if (IsTwoHandedMeleeWeapon(offHandForm))
			{
				return;
			}

			s_lastOffHandWeaponFormId = offHandForm->formID;
			s_lastOffHandIsSpell = false;
			s_lastOffHandWasProxy = false;
			const char* nm = nullptr;
			TESFullName* fullName = DYNAMIC_CAST(offHandForm, TESForm, TESFullName);
			if (fullName)
			{
				nm = fullName->GetName();
			}
			s_lastOffHandWeaponName = (nm && nm[0] != '\0') ? nm : std::string();
		}

		// Scene-graph mutation (reparent / detach / orphan cleanup) must NOT run on the HIGGS
		// pre-physics callback: that fires microseconds before hkpWorld::stepDeltaTime, so editing
		// a collision-bearing node there races the physics step and intermittently hard-freezes the
		// game (confirmed: the freeze only happens when the colliding shield mesh is moved). Instead
		// we marshal those edits onto the game thread via the SKSE task queue, which drains at a safe
		// point in the frame (outside the physics step). Only the per-frame DECISION runs on the
		// physics step; the actual RemoveChild/AttachChild happen on the game thread.
		bool s_sceneTaskQueued = false;

		class ShieldSceneGraphTask : public TaskDelegate
		{
		public:
			virtual void Run() override
			{
				s_sceneTaskQueued = false;
				if (s_traceFramesLeft > 0) FreezeTrace("[gt] ShieldSceneGraphTask run (detach + reparent on game thread)");
				EquipTrace("ShieldSceneGraphTask run (reparentPending=%d detachPending=%d keptAlive=%u)",
					s_reparentPending ? 1 : 0, s_detachReparentedMeshesPending ? 1 : 0, static_cast<unsigned>(s_removedNodes.size()));
				PruneRemovedNodes();
				ProcessPendingReparentDetach();
				PollShieldReparent();
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		// Called from the physics step. Queues ONE scene-graph task on the game thread when there is
		// pending reparent/detach work. The in-flight guard keeps us from piling up duplicate tasks
		// while the reparent window is open (~90 frames/sec). Both the physics callback and the SKSE
		// task run on the main thread (never concurrently), so the plain-bool guard is safe.
		void ScheduleShieldSceneGraphWork()
		{
			if (!g_task)
			{
				// No task interface - fall back to doing it inline (better than never reparenting).
				ProcessPendingReparentDetach();
				PollShieldReparent();
				return;
			}

			if (!s_reparentPending && !s_detachReparentedMeshesPending)
			{
				return;
			}

			if (s_sceneTaskQueued)
			{
				return;
			}

			s_sceneTaskQueued = true;
			g_task->AddTask(new ShieldSceneGraphTask());
		}

		void OnHiggsPrePhysicsStep(void* /*world*/)
		{
			const bool trace = (s_traceFramesLeft > 0);
			unsigned long long tk = 0;
			if (trace)
			{
				--s_traceFramesLeft;
				tk = ++s_traceTick;
			}

			if (trace) FreezeTrace("t%llu > UpdateLastOffHandWeapon", tk);
			UpdateLastMainHandOccupant();
			UpdateLastOffHandWeapon();
			if (trace) FreezeTrace("t%llu > UpdateProxyWeaponCollision", tk);
			UpdateProxyWeaponCollision();
			if (trace) FreezeTrace("t%llu > UpdateSpellWheelTracking", tk);
			UpdateSpellWheelTracking();
			if (trace) FreezeTrace("t%llu > UpdateMenuEquipTracking", tk);
			UpdateMenuEquipTracking();
			if (trace) FreezeTrace("t%llu > ProcessPendingMenuEquip", tk);
			ProcessPendingMenuEquip();
			if (trace) FreezeTrace("t%llu > ProcessPendingShieldEquip", tk);
			ProcessPendingShieldEquip();
			if (trace) FreezeTrace("t%llu > ScheduleShieldSceneGraphWork (detach+reparent deferred to game thread)", tk);
			ScheduleShieldSceneGraphWork();
			if (trace) FreezeTrace("t%llu > PollBlockingStance", tk);
			PollBlockingStance();
			if (trace) FreezeTrace("t%llu > PollOffHandRealShieldBlockingStance", tk);
			PollOffHandRealShieldBlockingStance();
			if (trace) FreezeTrace("t%llu > Poll2HWeaponBlockingStance", tk);
			Poll2HWeaponBlockingStance();
			if (trace) FreezeTrace("t%llu > Poll2HWeaponMainHandWithOffHandSpell", tk);
			Poll2HWeaponMainHandWithOffHandSpell();
			if (trace) FreezeTrace("t%llu > Tick2HManualOffhandCasting", tk);
			Tick2HManualOffhandCasting();
			if (trace) FreezeTrace("t%llu > PollShoulderHolsters", tk);
			PollShoulderHolsters();
			if (trace) FreezeTrace("t%llu tick complete (pre-physics returned; havok step next)", tk);
		}

		// DIAGNOSTIC: fires AFTER VRIK/HIGGS each frame, i.e. after the havok physics step. Combined
		// with the pre-physics breadcrumbs this localizes the hang: if the trace shows
		// "tick complete" but NEVER this POST marker, the freeze is inside the havok step itself; if
		// this POST marker prints and THEN the trace stops, the freeze is later in the frame
		// (render / 3D attach), not the physics step.
		void OnHiggsPostVrikPostHiggs()
		{
			++s_equipFrame;
			TickGrabEquip2HDrawMaintenance();
			if (s_traceFramesLeft > 0)
			{
				FreezeTrace("t%llu POST-physics marker (havok step + VRIK/HIGGS completed)", s_traceTick);
			}
		}

		class ShieldEquipEventHandler : public BSTEventSink<TESEquipEvent>
		{
		public:
			static ShieldEquipEventHandler* GetSingleton()
			{
				static ShieldEquipEventHandler instance;
				return &instance;
			}

			virtual EventResult ReceiveEvent(TESEquipEvent* evn, EventDispatcher<TESEquipEvent>* /*dispatcher*/) override
			{
				PlayerCharacter* player = *g_thePlayer;
				if (!evn || !player || !evn->actor)
				{
					return kEvent_Continue;
				}

				// Only care about the player equipping (not NPCs).
				Actor* actor = DYNAMIC_CAST(evn->actor, TESObjectREFR, Actor);
				if (!actor || actor != player)
				{
					return kEvent_Continue;
				}

				if (evn->equipped && evn->baseObject == GetProxyWeaponFormId())
				{
					if (TryHandleThrowCatchReEquip(actor, evn->baseObject))
					{
						return kEvent_Continue;
					}
				}

				// The proxy weapon left the main hand: restore the real shield and remove the proxy.
				if (!evn->equipped && s_activeShieldFormId != 0 && evn->baseObject == GetProxyWeaponFormId())
				{
					if (IsProxyThrowReEquipRedirectActive(evn->baseObject))
					{
						if (s_internalProxyUnequipExpected > 0)
						{
							--s_internalProxyUnequipExpected;
						}
						LOG_INFO("Weapon Unlocked VR: [throw] catch redirect proxy unequip consumed (not stowing)");
						return kEvent_Continue;
					}

					// Ignore the unequip we trigger ourselves while re-equipping the proxy to rebuild
					// its model for a newly selected shield - that isn't the player stowing the shield.
					if (s_internalProxyUnequipExpected > 0)
					{
						--s_internalProxyUnequipExpected;
						LOG_INFO("Weapon Unlocked VR: [inv] proxy unequip event SUPPRESSED (internal re-equip, remaining expected=%d)", s_internalProxyUnequipExpected);
						return kEvent_Continue;
					}

					if (IsShoulderHolsterPendingForProxy(evn->baseObject))
					{
						s_pendingProxyStow = false;
						LOG_INFO("Weapon Unlocked VR: [shoulder] proxy unequip -> immediate holster restore for shield %08X", s_activeShieldFormId);
						HandleProxyWeaponUnequipped(actor);
						return kEvent_Continue;
					}

				// The proxy left the main hand. This is EITHER the player stowing the shield OR a side
				// effect of equipping a DIFFERENT shield (equipping a shield while a weapon is in the
				// off hand knocks the proxy out of the main hand). Defer the stow: if a main-hand shield
				// equip arrives in the next few frames it cancels this (a switch), avoiding a restore
				// flow that would race the switch's proxy re-equip and freeze the game.
				if (!s_pendingProxyStow)
				{
					s_pendingProxyStow = true;
					LOG_INFO("Weapon Unlocked VR: [inv] proxy unequip - deferring stow (cancels if a shield switch follows) shield=%08X", s_activeShieldFormId);
					if (g_task)
					{
						g_task->AddTask(new ProxyStowTask(actor->formID, 5));
					}
				}
				return kEvent_Continue;
			}

			// DIAGNOSTIC: while the proxy shield occupies the main hand, a 1H weapon equipped to the off
			// hand sometimes renders on the main hand (same side as the shield). Dump the WEAPON/SHIELD
			// node attach state a few frames after the equip so we can see exactly where its mesh lands.
			if (evn->equipped && s_activeShieldFormId != 0 && evn->baseObject != GetProxyWeaponFormId())
			{
				TESForm* equippedForm = LookupFormByID(evn->baseObject);
				if (equippedForm && equippedForm->formType == kFormType_Weapon)
				{
					LOG_INFO("Weapon Unlocked VR: [diag] weapon %08X equipped while proxy shield active - scheduling hand-node dump", evn->baseObject);
					if (g_task)
					{
						g_task->AddTask(new HandAttachDiagTask(evn->baseObject, 6));
					}
					return kEvent_Continue;
				}
			}

			if (!evn->equipped)
			{
				return kEvent_Continue;
			}

				TESForm* item = LookupFormByID(evn->baseObject);
				if (!IsShield(item))
				{
					return kEvent_Continue;
				}

				ArmThrowCatchEquipIntentIfActive(item->formID);

				ArmTrace("shield equip event");

				// Figure out which hand the player asked for, using the shared spellwheel-orb / HIGGS /
				// menu-controller wiring (respects left-handed mode).
				bool intendedMainHand = false;
				bool fromMenu = false;
				const bool haveIntent = ResolveEquipHandIntentForForm(item->formID, intendedMainHand, fromMenu);

				if (haveIntent && intendedMainHand)
				{
					// A main-hand shield equip is a switch (or fresh equip), never a player stow. If the
					// proxy was just knocked out of the main hand by this very equip, cancel the pending
					// stow so the switch flow restores the previous shield instead of racing it.
					if (s_pendingProxyStow)
					{
						s_pendingProxyStow = false;
						LOG_INFO("Weapon Unlocked VR: [inv] main-hand shield equip -> cancelling pending proxy stow (treat as switch)");
					}

					TESObjectARMO* shieldArmor = DYNAMIC_CAST(item, TESForm, TESObjectARMO);
					const std::string shieldModelPath = GetShieldModelPath(shieldArmor);

					std::string shieldName;
					if (shieldArmor)
					{
						const char* nm = shieldArmor->fullName.GetName();
						if (nm && nm[0] != '\0')
						{
							shieldName = nm;
						}
					}

					// Defer whenever an equip menu is open - not just when the menu fallback attributed
					// the hand. Either way the menu is paused, so the conversion MUST wait for it to
					// close before the proxy's model rebuild can run on live physics frames.
					if (fromMenu || IsEquipMenuOpen())
					{
						// Equipped from a paused menu: queue the conversion and run it once the menu
						// closes (see ProcessPendingMenuEquip), so the proxy's model rebuild happens on
						// live physics frames and is actually visible.
						s_pendingMenuArmorFormId = item->formID;
						s_pendingMenuModelPath = shieldModelPath;
						s_pendingMenuName = shieldName;
						s_pendingMenuEquip = true;
						LOG_INFO("Weapon Unlocked VR: [inv] menu main-hand shield %08X queued; converting when menu closes", item->formID);
					}
					else if (s_conversionInProgress)
					{
						// A conversion is already running (e.g. the player is rapidly cycling shields).
						// Starting a second one now would race the first's equip/unequip churn and
						// inventory swap and freeze the engine. Queue this shield (latest wins) and run
						// it once the current conversion finishes - see ProcessPendingShieldEquip.
						s_pendingShieldFormId = item->formID;
						s_pendingShieldModel = shieldModelPath;
						s_pendingShieldName = shieldName;
						s_pendingShieldEquip = true;
						LOG_INFO("Weapon Unlocked VR: [inv] conversion busy - queued main-hand shield %08X (latest wins)", item->formID);
					}
					else
					{
						// Main-hand shields aren't supported by the engine; it forces them to the off
						// hand. Cancel that by unequipping from the off hand immediately, then equip the
						// proxy weapon (remodelled to look like this shield) into the main hand.
						ScheduleUnequipShieldFromOffHand(player, item, shieldModelPath, shieldName);
					}
				}
				// Shield equipped to the OFF hand (vanilla-supported): leave it alone. We deliberately
				// do NOT pull a weapon into the main hand here - the player asked that an off-hand shield
				// never auto-equips a weapon to the main hand.

				return kEvent_Continue;
			}

		private:
			ShieldEquipEventHandler() = default;
		};

		// ---- Swap Drop & Hold Redux integration (proxy shield) ------------------------------------
		UInt32 s_swapDropShieldDroppedRefId = 0;
		UInt32 s_swapDropShieldDroppedProxyFormId = 0;
		UInt32 s_swapDropShieldDroppedOriginalFormId = 0;

		void ClearSwapDropShieldDroppedMapping()
		{
			s_swapDropShieldDroppedRefId = 0;
			s_swapDropShieldDroppedProxyFormId = 0;
			s_swapDropShieldDroppedOriginalFormId = 0;
		}

		bool IsProxyShieldWeaponForm(UInt32 formId)
		{
			const UInt32 proxyFormId = GetProxyWeaponFormId();
			return proxyFormId != 0 && formId == proxyFormId;
		}

		const char* GetSafeFormNameForLog(TESForm* form)
		{
			if (!form)
			{
				return "<unnamed>";
			}

			TESFullName* fullName = DYNAMIC_CAST(form, TESForm, TESFullName);
			const char* name = fullName ? fullName->GetName() : nullptr;
			return (name && name[0]) ? name : "<unnamed>";
		}

		bool ResolveSwapDropShieldOriginalForm(
			const SwapDropAndHoldReduxAPI::WeaponHandEvent& event,
			TESForm*& outOriginalForm)
		{
			outOriginalForm = nullptr;

			UInt32 originalFormId = event.weaponFormID;
			if (IsProxyShieldWeaponForm(event.weaponFormID))
			{
				originalFormId = GetActiveShieldProxyOriginalFormId();
				if (originalFormId == 0
					&& s_swapDropShieldDroppedOriginalFormId != 0
					&& (event.weaponFormID == s_swapDropShieldDroppedProxyFormId
						|| (event.weaponRefID != 0 && event.weaponRefID == s_swapDropShieldDroppedRefId)))
				{
					originalFormId = s_swapDropShieldDroppedOriginalFormId;
				}
				if (originalFormId == 0)
				{
					originalFormId = s_persistedShieldFormId;
				}
				if (originalFormId == 0)
				{
					return false;
				}
			}

			TESForm* form = LookupFormByID(originalFormId);
			if (!form || !IsShield(form))
			{
				return false;
			}

			outOriginalForm = form;
			return true;
		}

		bool PrepareDroppedProxyShieldInventoryForGrabEquip(
			Actor* actor,
			UInt32 proxyFormId,
			TESForm* originalForm)
		{
			TESObjectREFR* actorRef = actor ? DYNAMIC_CAST(actor, Actor, TESObjectREFR) : nullptr;
			if (!actor || !actorRef || !originalForm)
			{
				return false;
			}

			TESForm* proxyForm = proxyFormId ? LookupFormByID(proxyFormId) : nullptr;
			if (proxyForm && IsItemInInventory(actor, proxyForm))
			{
				RemoveItemFromInventory(actorRef, proxyForm, 1, true);
				LOG_INFO("Weapon Unlocked VR: [swapdrop][shield] re-grab of dropped proxy %08X - removed proxy from inventory before original pipeline",
					proxyFormId);
			}

			if (!IsItemInInventory(actor, originalForm))
			{
				AddItemToInventory(actorRef, originalForm, 1, true);
				LOG_INFO("Weapon Unlocked VR: [swapdrop][shield] re-grab of dropped proxy - added original shield %08X to inventory for pipeline",
					originalForm->formID);
			}

			return true;
		}

		void OnSwapDropShieldTriggerHoldDropped(const SwapDropAndHoldReduxAPI::WeaponHandEvent& event)
		{
			if (event.eventType != SwapDropAndHoldReduxAPI::kTriggerHoldDropped)
			{
				return;
			}

			if (!IsProxyShieldWeaponForm(event.weaponFormID))
			{
				return;
			}

			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			// Hold-drop motion often looks like a throw; cancel false throw pending / suppress throw detect.
			NotifySwapDropTriggerHoldDrop(event.weaponFormID);

			// Cancel deferred stow restore (would put the real shield back -> inventory duplicate).
			// Shield convert already RemoveItem'd the original; do not touch inventory here.
			s_pendingProxyStow = false;
			s_pendingShieldEquip = false;
			s_pendingMenuEquip = false;

			const UInt32 originalFormId = (s_activeShieldFormId != 0)
				? s_activeShieldFormId
				: s_persistedShieldFormId;

			s_swapDropShieldDroppedRefId = event.weaponRefID;
			s_swapDropShieldDroppedProxyFormId = event.weaponFormID;
			s_swapDropShieldDroppedOriginalFormId = originalFormId;
			s_activeShieldFormId = 0;

			LOG_INFO("Weapon Unlocked VR: [swapdrop][shield] trigger-hold drop of PROXY %08X - stow cancelled, original %08X (world drop ref %08X)",
				event.weaponFormID, originalFormId, event.weaponRefID);
		}

		bool OnSwapDropShieldGrabEquipIntercept(const SwapDropAndHoldReduxAPI::WeaponHandEvent& event)
		{
			if (event.eventType != SwapDropAndHoldReduxAPI::kWeaponGrabEquipped &&
				event.eventType != SwapDropAndHoldReduxAPI::kSwapPullComplete)
			{
				return false;
			}

			TESForm* originalForm = nullptr;
			if (!ResolveSwapDropShieldOriginalForm(event, originalForm))
			{
				return false;
			}

			const bool isSwap = event.eventType == SwapDropAndHoldReduxAPI::kSwapPullComplete;
			const bool isProxyGrab = IsProxyShieldWeaponForm(event.weaponFormID);

			// Real shield grabbed with the off-hand controller: leave vanilla off-hand equip alone.
			if (!isSwap && !isProxyGrab && VRControllerIsOffHand(event.isLeftVRController))
			{
				return false;
			}

			// Cross-body swap that lands the shield in the off hand: vanilla is fine.
			if (isSwap && VRControllerIsOffHand(event.isLeftVRController))
			{
				return false;
			}

			if (GetActiveShieldProxyOriginalFormId() == originalForm->formID)
			{
				return false;
			}

			const bool fromDroppedProxy = isProxyGrab
				&& s_swapDropShieldDroppedOriginalFormId == originalForm->formID
				&& (event.weaponFormID == s_swapDropShieldDroppedProxyFormId
					|| (event.weaponRefID != 0 && event.weaponRefID == s_swapDropShieldDroppedRefId));

			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return false;
			}

			if (fromDroppedProxy)
			{
				if (!PrepareDroppedProxyShieldInventoryForGrabEquip(player, event.weaponFormID, originalForm))
				{
					return false;
				}
				ClearSwapDropShieldDroppedMapping();
			}

			const char* action = isSwap
				? "cross-body swap"
				: (fromDroppedProxy ? "grab equip (dropped proxy)" : "grab equip");

			LOG_INFO("Weapon Unlocked VR: [swapdrop][shield] intercepting %s for original shield %08X -> spellwheel/holster proxy pipeline (main hand, VR %s)",
				action,
				originalForm->formID,
				event.isLeftVRController ? "LEFT" : "RIGHT");

			// Proxy shields always convert to the main hand regardless of which controller grabbed.
			EquipOriginalItemViaIntentPipeline(player, originalForm, true, event.isLeftVRController);
			return true;
		}

		void OnSwapDropShieldWeaponHandEvent(const SwapDropAndHoldReduxAPI::WeaponHandEvent& event)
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

			const bool isProxy = IsProxyShieldWeaponForm(event.weaponFormID);
			const bool isShieldItem = isProxy || IsShield(form);
			if (!isShieldItem)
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
				UInt32 originalFormId = GetActiveShieldProxyOriginalFormId();
				if (originalFormId == 0 && s_swapDropShieldDroppedOriginalFormId != 0
					&& event.weaponFormID == s_swapDropShieldDroppedProxyFormId)
				{
					originalFormId = s_swapDropShieldDroppedOriginalFormId;
				}
				TESForm* originalForm = originalFormId ? LookupFormByID(originalFormId) : nullptr;
				LOG_INFO("Weapon Unlocked VR: [swapdrop][shield] %s attempted on PROXY %08X \"%s\" (original %08X \"%s\") - VR %s controller, dest game hand %s (src %s), ref %08X, pull %.1f",
					action,
					event.weaponFormID, GetSafeFormNameForLog(form),
					originalFormId, GetSafeFormNameForLog(originalForm),
					event.isLeftVRController ? "LEFT" : "RIGHT",
					event.isLeftGameHand ? "LEFT" : "RIGHT",
					event.sourceIsLeftGameHand ? "LEFT" : "RIGHT",
					event.weaponRefID, event.pullSpeed);
			}
			else
			{
				LOG_INFO("Weapon Unlocked VR: [swapdrop][shield] %s attempted on shield %08X \"%s\" - VR %s controller, dest game hand %s (src %s), ref %08X, pull %.1f",
					action,
					event.weaponFormID, GetSafeFormNameForLog(form),
					event.isLeftVRController ? "LEFT" : "RIGHT",
					event.isLeftGameHand ? "LEFT" : "RIGHT",
					event.sourceIsLeftGameHand ? "LEFT" : "RIGHT",
					event.weaponRefID, event.pullSpeed);
			}
		}
	}

	// Shared with other equip handlers (e.g. greatswords). Mirrors the hand detection the shield
	// logic uses: shoulder holster draw controller, spellwheel orb intent, then inventory menu
	// controller. Respects left-handed mode.
	bool ResolveEquipHandIntentForForm(UInt32 equippedFormId, bool& outIntendedMainHand, bool& outFromMenu)
	{
		outIntendedMainHand = false;
		outFromMenu = false;

		bool shoulderIsLeftVR = false;
		if (TryGetShoulderDrawEquipIntentVRLeft(shoulderIsLeftVR, equippedFormId))
		{
			outIntendedMainHand = !IsOffHandVRController(shoulderIsLeftVR);
			LOG_INFO("Weapon Unlocked VR: [shoulder] draw equip intent -> %s hand (VR controller %s)",
				outIntendedMainHand ? "main" : "off", shoulderIsLeftVR ? "LEFT" : "RIGHT");
			return true;
		}

		// Inventory / favorites menu (game pauses - poll cannot run; read controllers now).
		if (IsEquipMenuOpen())
		{
			bool leftDown = false;
			bool rightDown = false;
			GetControllerEquipButtonDown(true, leftDown);
			GetControllerEquipButtonDown(false, rightDown);

			bool menuIsLeftVR = false;
			bool gotMenuHand = false;

			if (leftDown != rightDown)
			{
				menuIsLeftVR = leftDown;
				gotMenuHand = true;
			}
			else if (TryGetMenuEquipIntentVRLeft(menuIsLeftVR))
			{
				gotMenuHand = true;
			}

			if (gotMenuHand)
			{
				outIntendedMainHand = !IsOffHandVRController(menuIsLeftVR);
				outFromMenu = true;
				ClearSpellwheelHandIntent();
				LOG_INFO("Weapon Unlocked VR: [menu] equip intent -> %s hand (VR controller %s)",
					outIntendedMainHand ? "main" : "off", menuIsLeftVR ? "LEFT" : "RIGHT");
				return true;
			}
		}

		// Spellwheel: live controller at equip time beats stale wheel intent (e.g. off-hand wheel
		// intent still fresh while the player confirms a main-hand swap from the main wheel menu).
		if (HasRecentSpellwheelActivity())
		{
			if (TryGetLiveVRControllerHand(outIntendedMainHand))
			{
				ClearSpellwheelHandIntent();
				LOG_INFO("Weapon Unlocked VR: [spellwheel] live controller at equip -> %s hand",
					outIntendedMainHand ? "main" : "off");
				return true;
			}

			if (HasFreshSpellwheelHandIntent(SpellwheelHandIntent::MainHand))
			{
				ClearSpellwheelHandIntent();
				outIntendedMainHand = true;
				return true;
			}
			if (HasFreshSpellwheelHandIntent(SpellwheelHandIntent::OffHand))
			{
				ClearSpellwheelHandIntent();
				outIntendedMainHand = false;
				return true;
			}
		}

		return false;
	}

	bool ResolveEquipHandIntent(bool& outIntendedMainHand, bool& outFromMenu)
	{
		return ResolveEquipHandIntentForForm(0, outIntendedMainHand, outFromMenu);
	}

	bool VRControllerIsOffHand(bool isLeftVRController)
	{
		return IsOffHandVRController(isLeftVRController);
	}

	void SetShoulderHolsterDrawEquipIntent(bool isLeftVRController, UInt32 formId)
	{
		s_hasShoulderDrawEquipIntent = true;
		s_shoulderDrawEquipIntentIsLeftVR = isLeftVRController;
		s_shoulderDrawEquipIntentFormId = formId;
		s_shoulderDrawEquipIntentTime = std::chrono::steady_clock::now();
		LOG_INFO("Weapon Unlocked VR: [shoulder] draw equip intent armed (VR controller %s, item %08X)",
			isLeftVRController ? "LEFT" : "RIGHT", formId);
	}

	void EquipOriginalItemViaIntentPipeline(Actor* actor, TESForm* originalForm, bool intendedMainHand, bool vrControllerIsLeft)
	{
		EquipManager* equipMan = EquipManager::GetSingleton();
		if (!actor || !originalForm || !equipMan)
		{
			return;
		}

		const bool mainHandIsLeftGameHand = IsMainHandLeftGameHand();
		BGSEquipSlot* slot = nullptr;
		if (originalForm->formType == kFormType_Armor)
		{
			const bool offHandIsLeftGameHand = !mainHandIsLeftGameHand;
			slot = offHandIsLeftGameHand ? GetLeftHandSlot() : GetRightHandSlot();
		}
		else
		{
			const bool targetIsLeftGameHand = intendedMainHand ? mainHandIsLeftGameHand : !mainHandIsLeftGameHand;
			slot = targetIsLeftGameHand ? GetLeftHandSlot() : GetRightHandSlot();
		}

		SetShoulderHolsterDrawEquipIntent(vrControllerIsLeft, originalForm->formID);
		LOG_INFO("Weapon Unlocked VR: [throw] catch re-equip: original %08X via spellwheel/holster pipeline (%s hand, VR %s)",
			originalForm->formID,
			intendedMainHand ? "main" : "off",
			vrControllerIsLeft ? "LEFT" : "RIGHT");
		CALL_MEMBER_FN(equipMan, EquipItem)(actor, originalForm, nullptr, 1, slot, true, false, false, nullptr);
	}

	bool ArmThrowCatchEquipIntentIfActive(UInt32 equippedFormId)
	{
		UInt32 proxyFormId = 0;
		UInt32 originalFormId = 0;
		bool vrControllerIsLeft = false;
		bool intendedMainHand = false;
		if (!QueryProxyThrowCatchReEquip(
			equippedFormId, proxyFormId, originalFormId, vrControllerIsLeft, intendedMainHand))
		{
			return false;
		}

		if (equippedFormId != originalFormId)
		{
			return false;
		}

		CancelProxyThrowUnequipPending(proxyFormId);
		s_pendingProxyStow = false;
		Cancel2HProxyPendingStow(proxyFormId);
		SetShoulderHolsterDrawEquipIntent(vrControllerIsLeft, originalFormId);
		LOG_INFO("Weapon Unlocked VR: [throw] catch re-equip: armed throw-hand intent for original %08X (VR %s, %s hand)",
			originalFormId,
			vrControllerIsLeft ? "LEFT" : "RIGHT",
			intendedMainHand ? "main" : "off");
		return true;
	}

	bool TryHandleThrowCatchReEquip(Actor* actor, UInt32 equippedFormId)
	{
		if (!actor || !g_task || equippedFormId == 0)
		{
			return false;
		}

		UInt32 proxyFormId = 0;
		UInt32 originalFormId = 0;
		bool vrControllerIsLeft = false;
		bool intendedMainHand = false;
		if (!QueryProxyThrowCatchReEquip(
			equippedFormId, proxyFormId, originalFormId, vrControllerIsLeft, intendedMainHand))
		{
			return false;
		}

		if (equippedFormId == originalFormId)
		{
			TESForm* proxyForm = LookupFormByID(proxyFormId);
			if (!proxyForm || !IsItemWorn(actor, proxyForm))
			{
				return ArmThrowCatchEquipIntentIfActive(equippedFormId);
			}
		}

		if (s_throwCatchRedirectScheduled)
		{
			return true;
		}

		s_throwCatchRedirectScheduled = true;
		LOG_INFO("Weapon Unlocked VR: [throw] catch re-equip scheduled: proxy %08X -> original %08X (VR %s, %s hand)",
			proxyFormId,
			originalFormId,
			vrControllerIsLeft ? "LEFT" : "RIGHT",
			intendedMainHand ? "main" : "off");
		g_task->AddTask(new ThrowCatchRedirectTask(
			actor->formID, proxyFormId, originalFormId, vrControllerIsLeft, intendedMainHand, 2));
		return true;
	}

	void SetupShieldMainHandLog()
	{
		EventDispatcherList* dispatcherList = GetEventDispatcherList();
		if (dispatcherList)
		{
			dispatcherList->unk4D0.AddEventSink(ShieldEquipEventHandler::GetSingleton());
			LOG_INFO("Weapon Unlocked VR: Registered shield main-hand equip logger.");
		}
		else
		{
			_ERROR("Weapon Unlocked VR: Failed to register shield main-hand equip logger.");
		}
	}

	void ArmFreezeTrace(const char* reason)
	{
		ArmTrace(reason ? reason : "external");
	}

	void ApplyMeleeBlockingVelocityThreshold()
	{
		// Mirror DualWieldBlockVR: relax the melee linear-velocity gate so a WEAPON block engages and
		// holds even while the weapon is being moved into / held in the pose. Without this the engine
		// cancels the 2H weapon block the moment the weapon's speed crosses the (low) default threshold.
		if (blockingVelocityThreshold >= 0.0f)
		{
			*g_fMeleeLinearVelocityThreshold_Blocking = blockingVelocityThreshold;
			LOG_INFO("Weapon Unlocked VR: set fMeleeLinearVelocityThreshold_Blocking = %.3f (for 2H weapon blocking)",
				blockingVelocityThreshold);
		}
	}

	void NotifyOffHand2HEquipKeepShield()
	{
		NotifyOffHand2HEquipKeepShieldImpl();
	}

	void NotifyMainHand2HEquipStowShield(Actor* actor)
	{
		NotifyMainHand2HEquipStowShieldImpl(actor);
	}

	void NotifyOffHand2HProxyReady(const char* twoHandModelPath)
	{
		NotifyOffHand2HProxyReadyImpl(twoHandModelPath);
	}

	void CleanupProxyWeaponOnLoad()
	{
		PlayerCharacter* player = *g_thePlayer;
		if (!player || !g_task)
		{
			return;
		}

		// Our proxy enchant ability is a runtime-created (dynamic) form that does not survive a
		// save/load, so drop our references rather than touching a now-invalid form. A fresh one
		// is created on demand the next time a proxy shield is equipped.
		for (int i = 0; i < kProxySpellPoolSize; ++i)
		{
			s_proxySpellPool[i] = nullptr;
		}
		s_proxySpellPoolIndex = 0;
		s_appliedProxySpell = nullptr;
		s_armorEffectSetting = nullptr;
		s_pendingProxyStow = false;
		s_internalProxyUnequipExpected = 0;
		s_conversionInProgress = false;
		s_pendingShieldEquip = false;
		s_pendingShieldFormId = 0;
		s_pendingShieldModel.clear();
		s_pendingShieldName.clear();
		s_proxyWeaponCollisionDisabled = false;
		s_collisionReenabledForActiveShield = false;
		s_collisionReenableFramesLeft = shieldCollisionReenableFrames;
		s_lastOffHandWeaponFormId = 0;
		s_lastOffHandWeaponName.clear();
		s_lastOffHandIsSpell = false;
		s_lastOffHandWasProxy = false;
		s_proxyShieldOffManualCastArmed = false;
		StopProxyShieldOffHandManualCast();
		s_inOffHandRealShieldBlockingStance = false;
		s_offHandRealShieldBlockStanceStableCount = 0;
		s_offHandShieldMainManualCastArmed = false;
		StopOffHandShieldMainHandManualCast();
		s_lastMainHandSpellFormId = 0;
		s_lastMainHandOccupantIsSpell = false;

		// Drop our reparented-mesh references - the previous session's scene graph is gone. The
		// reparent refresh below (if a proxy is still worn) re-tracks the fresh meshes.
		s_reparentedMesh3rd = nullptr;
		s_reparentedMesh1st = nullptr;
		s_detachReparentedMeshesPending = false;
		s_pendingDetachMesh3rd = nullptr;
		s_pendingDetachMesh1st = nullptr;
		s_detachDelayRunsLeft = 0;
		s_reseatShieldPending = false;
		s_reseatScheduled = false;
		s_reparentExclude3rd = nullptr;
		s_reparentExclude1st = nullptr;
		s_offHand2HModelBasename.clear();
		s_activeShieldModelBasename.clear();

		// A load doesn't fire an equip event, so the per-frame reparent never runs. If we loaded with
		// our proxy shield still worn, refresh the reparent now: it moves the shield mesh onto the
		// WEAPON node and clears any stale mesh orphaned there (orphan cleanup). Gated on the proxy
		// actually being worn so it can never grab a real off-hand shield's mesh.
		TESForm* proxyForm = LookupFormByID(GetProxyWeaponFormId());
		if (proxyForm && IsItemWorn(player, proxyForm))
		{
			LOG_INFO("Weapon Unlocked VR: [load] proxy shield worn on load - refreshing reparent + orphan cleanup");
			BeginShieldReparentPolling(player->formID);
		}

		g_task->AddTask(new CleanupStrayProxyTask(player->formID, GetProxyWeaponFormId(), 60));
	}

	namespace
	{
		const UInt32 kSerializationUniqueID = 'SUVR';
		const UInt32 kShieldRecordType = 'SHLD';
		const UInt32 kShieldRecordVersion = 1;

		// SKSE co-save SAVE: persist the original shield the active proxy stands in for (0 if none).
		void ShieldSaveCallback(SKSESerializationInterface* intfc)
		{
			if (intfc->OpenRecord(kShieldRecordType, kShieldRecordVersion))
			{
				const UInt32 shieldId = s_activeShieldFormId;
				intfc->WriteRecordData(&shieldId, sizeof(shieldId));
				LOG_INFO("Weapon Unlocked VR: [save] persisted active shield form %08X to co-save", shieldId);
			}

			// Same callback set persists the greatsword proxy's original weapon too.
			GreatswordWriteSaveRecord(intfc);
			ShoulderHolsterWriteSaveRecord(intfc);
		}

		// SKSE co-save LOAD: recover the persisted shield id and resolve it for the current load order.
		void ShieldLoadCallback(SKSESerializationInterface* intfc)
		{
			s_persistedShieldFormId = 0;

			UInt32 type = 0;
			UInt32 version = 0;
			UInt32 length = 0;
			while (intfc->GetNextRecordInfo(&type, &version, &length))
			{
				if (ShoulderHolsterHandleLoadRecord(intfc, type, length))
				{
					continue;
				}

				// Greatsword records are handled by the greatsword module (shared callback set).
				if (GreatswordHandleLoadRecord(intfc, type, length))
				{
					continue;
				}

				if (type != kShieldRecordType)
				{
					continue;
				}

				UInt32 savedId = 0;
				if (length >= sizeof(savedId) && intfc->ReadRecordData(&savedId, sizeof(savedId)) == sizeof(savedId))
				{
					UInt32 resolvedId = 0;
					if (savedId != 0 && intfc->ResolveFormId(savedId, &resolvedId))
					{
						s_persistedShieldFormId = resolvedId;
					}
					LOG_INFO("Weapon Unlocked VR: [load] recovered persisted shield form %08X (resolved %08X)", savedId, s_persistedShieldFormId);
				}
			}
		}

		// SKSE REVERT: fires before a load / on new game. Clear stale persisted state.
		void ShieldRevertCallback(SKSESerializationInterface* /*intfc*/)
		{
			s_persistedShieldFormId = 0;
			GreatswordResetPersisted();
			ShoulderHolsterResetPersisted();
		}
	}

	void RegisterSwapDropAndHoldShieldLogging(SwapDropAndHoldReduxAPI::ISwapDropAndHoldReduxInterface001* api)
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

		api->AddWeaponGrabEquipInterceptCallback(OnSwapDropShieldGrabEquipIntercept);
		api->AddTriggerHoldDroppedCallback(OnSwapDropShieldTriggerHoldDropped);
		api->AddWeaponHandEventCallback(OnSwapDropShieldWeaponHandEvent);
		_MESSAGE("Weapon Unlocked VR: registered Swap Drop & Hold Redux shield grab-equip / drop / swap intercept + logging.");
	}

	void RegisterShieldSerialization(SKSESerializationInterface* serialization, PluginHandle pluginHandle)
	{
		if (!serialization)
		{
			LOG_INFO("Weapon Unlocked VR: No SKSE serialization interface - shield persistence across hard loads disabled.");
			return;
		}

		serialization->SetUniqueID(pluginHandle, kSerializationUniqueID);
		serialization->SetRevertCallback(pluginHandle, ShieldRevertCallback);
		serialization->SetSaveCallback(pluginHandle, ShieldSaveCallback);
		serialization->SetLoadCallback(pluginHandle, ShieldLoadCallback);
		LOG_INFO("Weapon Unlocked VR: Registered shield co-save serialization (persists original shield across hard loads).");
	}

	void RegisterShieldMainHandLogCallbacks(PluginHandle pluginHandle, SKSEMessagingInterface* messaging)
	{
		s_spellwheelInterface = spellwheelPluginApi::getSpellWheelInterface001(pluginHandle, messaging);

		if (s_spellwheelInterface)
		{
			LOG_INFO("Weapon Unlocked VR: Got SpellWheelVR interface. Buildnumber: %u", s_spellwheelInterface->getBuildNumber());
		}
		else
		{
			LOG_INFO("Weapon Unlocked VR: Did not get SpellWheelVR interface (shield main-hand logging relies on SpellWheelVR for hand detection).");
		}

		if (higgsInterface)
		{
			higgsInterface->AddPrePhysicsStepCallback(OnHiggsPrePhysicsStep);
			higgsInterface->AddPostVrikPostHiggsCallback(OnHiggsPostVrikPostHiggs);
			LOG_INFO("Weapon Unlocked VR: Registered HIGGS pre-physics tick for shield/weapon per-frame logic.");
		}
	}

	UInt32 GetProxyShieldWeaponFormId()
	{
		return GetProxyWeaponFormId();
	}

	UInt32 GetActiveShieldProxyOriginalFormId()
	{
		return s_activeShieldFormId;
	}

	bool IsInternalShieldProxyUnequipExpected()
	{
		return s_internalProxyUnequipExpected > 0;
	}

	bool IsShieldProxyStowPending()
	{
		return s_pendingProxyStow;
	}

	void CompleteShieldProxyStowRestore(Actor* actor)
	{
		HandleProxyWeaponUnequipped(actor);
	}

	bool IsPlayerShieldForm(TESForm* form)
	{
		return IsShield(form);
	}

	bool IsOffHandShieldMainHandManualCastArmed()
	{
		return s_offHandShieldMainManualCastArmed;
	}

	bool OffHandShieldMainHandManualCastEligible(Actor* actor)
	{
		if (s_offHandShieldMainManualCastArmed)
		{
			return OffHandShieldMainHandManualCastMaintainEligibleImpl(actor);
		}
		return OffHandShieldMainHandManualCastArmEligibleImpl(actor);
	}

	bool IsOffHandRealShieldEquipped(Actor* actor)
	{
		return OffHandHasRealShield(actor);
	}

	void DisarmOffHandShieldMainHandManualCast()
	{
		DisarmOffHandShieldMainHandManualCastImpl();
	}

	bool IsProxyShieldOffHandManualCastArmed()
	{
		return s_proxyShieldOffManualCastArmed;
	}

	bool ProxyShieldOffHandManualCastEligible(Actor* actor)
	{
		return ProxyShieldOffHandManualCastEligibleImpl(actor);
	}

	void DisarmProxyShieldOffHandManualCast()
	{
		DisarmProxyShieldOffHandManualCastImpl();
	}
}
