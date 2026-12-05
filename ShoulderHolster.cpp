#include "ShoulderHolster.h"

#include "config.h"
#include "ControllerStateCache.h"
#include "MenuSafety.h"
#include "2hWeaponsEitherHand.h"
#include "ShieldMainHandLog.h"
#include "HandEquipIntent.h"
#include "WeaponThrowDetect.h"

#include "skse64/GameAPI.h"
#include "skse64/GameReferences.h"
#include "skse64/GameObjects.h"
#include "skse64/GameForms.h"
#include "skse64/GameExtraData.h"
#include "skse64/GameData.h"
#include "skse64/GameRTTI.h"
#include "skse64/GameVR.h"
#include "skse64/NiNodes.h"
#include "skse64/NiObjects.h"
#include "skse64/gamethreads.h"
#include "skse64/PapyrusVM.h"

#include <chrono>
#include <cmath>

namespace BarebonesVR
{
	extern SKSETaskInterface* g_task;

	namespace
	{
		// World-space direction of a node's local axis (column 'axis' of its world rotation matrix).
		NiPoint3 NodeAxisWorld(const NiMatrix33& rot, int axis)
		{
			if (axis < 0 || axis > 2)
			{
				axis = 1;
			}
			return NiPoint3(rot.data[0][axis], rot.data[1][axis], rot.data[2][axis]);
		}

		// Horizontal (XY-plane) component of v, normalized. False if degenerate (e.g. looking straight up).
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

		// Left-handed mode swaps which physical VR controller a given game hand maps to (mirrors the
		// mapping used by the manual-cast haptics so the pulse lands on the controller really holding
		// the weapon).
		bool GameHandToVRControllerIsLeft(bool isLeftGameHand)
		{
			return (leftHandedMode != 0) ? !isLeftGameHand : isLeftGameHand;
		}

		void TriggerHandHaptic(bool isLeftVRController, unsigned short durationMicroSec)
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

		const char* ButtonStateLabel(bool down)
		{
			return down ? "down" : "up";
		}

		bool IsHolsterEligibleProxyForm(UInt32 formID)
		{
			if (formID == 0)
			{
				return false;
			}
			if (IsManaged2HProxyForm(formID))
			{
				return true;
			}
			return formID == GetProxyShieldWeaponFormId();
		}

		enum class HolsterTrackMode
		{
			EmptyHandBone,
			ProxyWeapon,
			RealShield,
			RealRanged
		};

		bool IsPlayerBowOrCrossbowForm(TESForm* form)
		{
			TESObjectWEAP* weapon = form ? DYNAMIC_CAST(form, TESForm, TESObjectWEAP) : nullptr;
			if (!weapon)
			{
				return false;
			}

			switch (weapon->gameData.type)
			{
			case TESObjectWEAP::GameData::kType_Bow:
			case TESObjectWEAP::GameData::kType_Bow2:
			case TESObjectWEAP::GameData::kType_CrossBow:
			case TESObjectWEAP::GameData::kType_CBow:
				return true;
			default:
				return false;
			}
		}

		bool IsCrossbowForm(TESForm* form)
		{
			TESObjectWEAP* weapon = form ? DYNAMIC_CAST(form, TESForm, TESObjectWEAP) : nullptr;
			if (!weapon)
			{
				return false;
			}

			switch (weapon->gameData.type)
			{
			case TESObjectWEAP::GameData::kType_CrossBow:
			case TESObjectWEAP::GameData::kType_CBow:
				return true;
			default:
				return false;
			}
		}

		bool IsPlayerStaffForm(TESForm* form)
		{
			TESObjectWEAP* weapon = form ? DYNAMIC_CAST(form, TESForm, TESObjectWEAP) : nullptr;
			if (!weapon)
			{
				return false;
			}

			switch (weapon->gameData.type)
			{
			case TESObjectWEAP::GameData::kType_Staff:
			case TESObjectWEAP::GameData::kType_Staff2:
				return true;
			default:
				return false;
			}
		}

		bool IsDirectHolsterWeaponForm(TESForm* form)
		{
			return IsPlayerBowOrCrossbowForm(form) || IsPlayerStaffForm(form);
		}

		bool IsHolsterEligibleRealHeldWeapon(TESForm* equipped, bool /*isLeftGameHand*/)
		{
			if (!equipped || IsHolsterEligibleProxyForm(equipped->formID))
			{
				return false;
			}
			return IsDirectHolsterWeaponForm(equipped);
		}

		bool IsMainHandGameHand(bool isLeftGameHand)
		{
			return (leftHandedMode != 0) ? isLeftGameHand : !isLeftGameHand;
		}

		bool IsHeldHolsterWeaponWornOnEitherHand(PlayerCharacter* player, TESForm* weapon)
		{
			return player && weapon
				&& (player->GetEquippedObject(true) == weapon || player->GetEquippedObject(false) == weapon);
		}

		const char* DirectHolsterWeaponLabel(TESForm* form)
		{
			if (IsPlayerStaffForm(form))
			{
				return "staff";
			}
			if (IsCrossbowForm(form))
			{
				return "crossbow";
			}
			if (IsPlayerBowOrCrossbowForm(form))
			{
				return "bow";
			}
			return "weapon";
		}

		struct HeldWeaponHolsterContext
		{
			TESForm* weapon = nullptr;
			// VR/controller node to track for shoulder zone detection.
			bool trackLeftGameHand = false;
			// Game equip slot that actually wears the weapon.
			bool wornLeftGameHand = false;
			bool active = false;
		};

		// Skyrim VR can keep two-handed held weapons on the opposite equip slot from the main-hand
		// controller that is raised to the shoulder (same pattern as bows).
		HeldWeaponHolsterContext ResolveHeldWeaponHolsterContext(PlayerCharacter* player, bool isLeftGameHand)
		{
			HeldWeaponHolsterContext ctx{};
			if (!player)
			{
				return ctx;
			}

			TESForm* direct = player->GetEquippedObject(isLeftGameHand);
			if (IsHolsterEligibleRealHeldWeapon(direct, isLeftGameHand))
			{
				ctx.weapon = direct;
				ctx.trackLeftGameHand = isLeftGameHand;
				ctx.wornLeftGameHand = isLeftGameHand;
				ctx.active = true;
				return ctx;
			}

			if (IsMainHandGameHand(isLeftGameHand))
			{
				TESForm* opposite = player->GetEquippedObject(!isLeftGameHand);
				if (IsHolsterEligibleRealHeldWeapon(opposite, !isLeftGameHand))
				{
					ctx.weapon = opposite;
					ctx.trackLeftGameHand = isLeftGameHand;
					ctx.wornLeftGameHand = !isLeftGameHand;
					ctx.active = true;
				}
			}

			return ctx;
		}

		bool ShouldSkipDuplicateHeldWeaponHolsterPoll(PlayerCharacter* player, bool isLeftGameHand)
		{
			if (!player || IsMainHandGameHand(isLeftGameHand))
			{
				return false;
			}

			TESForm* offHandEquipped = player->GetEquippedObject(isLeftGameHand);
			if (!IsHolsterEligibleRealHeldWeapon(offHandEquipped, isLeftGameHand))
			{
				return false;
			}

			const bool mainHandIsLeft = IsMainHandGameHand(true);
			TESForm* mainHandEquipped = player->GetEquippedObject(mainHandIsLeft);
			if (!IsDirectHolsterWeaponForm(mainHandEquipped))
			{
				return true;
			}

			return false;
		}

		struct HandHolsterState
		{
		// 0 = not in a zone, 1 = left shoulder, 2 = right shoulder.
			int currentZone = 0;
			std::chrono::steady_clock::time_point lastHaptic{};
			std::chrono::steady_clock::time_point zoneEnteredAt{};
			bool zoneDwellLogged = false;
			bool triggerWasDown = false;
		};

		void ClearShoulderZoneTrackingState(HandHolsterState& state)
		{
			state.currentZone = 0;
			state.zoneEnteredAt = {};
			state.zoneDwellLogged = false;
			state.triggerWasDown = false;
		}

		bool IsShoulderZoneDwellSatisfied(const HandHolsterState& state, const std::chrono::steady_clock::time_point& now)
		{
			if (state.currentZone == 0)
			{
				return false;
			}
			if (shoulderZoneDwellMs <= 0)
			{
				return true;
			}
			if (state.zoneEnteredAt == std::chrono::steady_clock::time_point{})
			{
				return false;
			}
			return (now - state.zoneEnteredAt) >= std::chrono::milliseconds(shoulderZoneDwellMs);
		}

		float ShoulderZoneDwellRemainingSeconds(const HandHolsterState& state, const std::chrono::steady_clock::time_point& now)
		{
			if (shoulderZoneDwellMs <= 0 || state.currentZone == 0 || state.zoneEnteredAt == std::chrono::steady_clock::time_point{})
			{
				return 0.0f;
			}
			const auto remaining = std::chrono::milliseconds(shoulderZoneDwellMs) - (now - state.zoneEnteredAt);
			if (remaining <= std::chrono::milliseconds::zero())
			{
				return 0.0f;
			}
			return static_cast<float>(std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count()) / 1000.0f;
		}

		HandHolsterState s_leftGameHand;
		HandHolsterState s_rightGameHand;

		const UInt32 kShoulderHolsterRecordType = 'SHLT';
		const UInt32 kShoulderHolsterRecordVersion = 1;

		struct PendingShoulderHolster
		{
			bool active = false;
			int shoulderZone = 0; // 1 = left shoulder, 2 = right shoulder
			UInt32 originalFormId = 0;
			UInt32 proxyFormId = 0;
		};

		PendingShoulderHolster s_pendingHolster;
		UInt32 s_leftShoulderFormId = 0;
		UInt32 s_rightShoulderFormId = 0;
		std::chrono::steady_clock::time_point s_leftShoulderHolsterTime{};
		std::chrono::steady_clock::time_point s_rightShoulderHolsterTime{};
		constexpr std::chrono::milliseconds kShoulderDrawGuardDuration{ 2500 };

		const char* ShoulderZoneLabel(int zone)
		{
			return zone == 1 ? "LEFT" : "RIGHT";
		}

		UInt32& ShoulderSlotRef(int shoulderZone)
		{
			return shoulderZone == 1 ? s_leftShoulderFormId : s_rightShoulderFormId;
		}

		std::chrono::steady_clock::time_point& ShoulderHolsterTimeRef(int shoulderZone)
		{
			return shoulderZone == 1 ? s_leftShoulderHolsterTime : s_rightShoulderHolsterTime;
		}

		void MarkShoulderHolsterComplete(int shoulderZone)
		{
			ShoulderHolsterTimeRef(shoulderZone) = std::chrono::steady_clock::now();
			LOG_INFO("Weapon Unlocked VR: [shoulder] %s shoulder draw guard started (%.1fs)",
				ShoulderZoneLabel(shoulderZone),
				static_cast<double>(kShoulderDrawGuardDuration.count()) / 1000.0);
		}

		bool IsShoulderDrawGuardActive(int shoulderZone)
		{
			const std::chrono::steady_clock::time_point holsterTime = ShoulderHolsterTimeRef(shoulderZone);
			if (holsterTime == std::chrono::steady_clock::time_point{})
			{
				return false;
			}
			return (std::chrono::steady_clock::now() - holsterTime) < kShoulderDrawGuardDuration;
		}

		float ShoulderDrawGuardRemainingSeconds(int shoulderZone)
		{
			const std::chrono::steady_clock::time_point holsterTime = ShoulderHolsterTimeRef(shoulderZone);
			if (holsterTime == std::chrono::steady_clock::time_point{})
			{
				return 0.0f;
			}
			const auto remaining = kShoulderDrawGuardDuration - (std::chrono::steady_clock::now() - holsterTime);
			if (remaining <= std::chrono::milliseconds::zero())
			{
				return 0.0f;
			}
			return static_cast<float>(std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count()) / 1000.0f;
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

		void BeginPendingShoulderHolster(int shoulderZone, UInt32 originalFormId, UInt32 proxyFormId)
		{
			s_pendingHolster.active = true;
			s_pendingHolster.shoulderZone = shoulderZone;
			s_pendingHolster.originalFormId = originalFormId;
			s_pendingHolster.proxyFormId = proxyFormId;
			LOG_INFO("Weapon Unlocked VR: [shoulder] holster pending: original %08X -> %s shoulder (proxy %08X)",
				originalFormId, ShoulderZoneLabel(shoulderZone), proxyFormId);
		}

		void ClearPendingShoulderHolster(const char* reason)
		{
			if (s_pendingHolster.active)
			{
				LOG_INFO("Weapon Unlocked VR: [shoulder] holster pending cleared (%s)", reason ? reason : "unknown");
			}
			s_pendingHolster = PendingShoulderHolster{};
		}

		class ShoulderHolsterUnequipTask : public TaskDelegate
		{
		public:
			int m_shoulderZone = 0;
			bool m_isLeftGameHand = false;
			UInt32 m_proxyFormId = 0;
			UInt32 m_originalFormId = 0;

			ShoulderHolsterUnequipTask(int shoulderZone, bool isLeftGameHand, UInt32 proxyFormId, UInt32 originalFormId)
				: m_shoulderZone(shoulderZone)
				, m_isLeftGameHand(isLeftGameHand)
				, m_proxyFormId(proxyFormId)
				, m_originalFormId(originalFormId)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(ShoulderHolsterUnequipTask);
				PlayerCharacter* player = *g_thePlayer;
				if (!player)
				{
					return;
				}

				Actor* actor = player;
				TESForm* equipped = player->GetEquippedObject(m_isLeftGameHand);
				if (!equipped || equipped->formID != m_proxyFormId)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - proxy %08X no longer worn on %s hand",
						m_proxyFormId, m_isLeftGameHand ? "LEFT" : "RIGHT");
					return;
				}

				if (s_pendingHolster.active)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - another holster is already in progress");
					return;
				}

				BeginPendingShoulderHolster(m_shoulderZone, m_originalFormId, m_proxyFormId);

				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!equipMan)
				{
					ClearPendingShoulderHolster("EquipManager unavailable");
					return;
				}

				ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
					actor->extraData.GetByType(kExtraData_ContainerChanges));
				BaseExtraList* rightList = nullptr;
				BaseExtraList* leftList = nullptr;
				if (containerChanges && containerChanges->data)
				{
					InventoryEntryData* entryData = containerChanges->data->FindItemEntry(equipped);
					if (entryData)
					{
						entryData->GetExtraWornBaseLists(&rightList, &leftList);
					}
				}

				TESForm* proxyForm = LookupFormByID(m_proxyFormId);
				if (!proxyForm)
				{
					ClearPendingShoulderHolster("proxy form missing");
					return;
				}

				LOG_INFO("Weapon Unlocked VR: [shoulder] unequipping proxy %08X from %s hand for %s shoulder holster",
					m_proxyFormId, m_isLeftGameHand ? "LEFT" : "RIGHT", ShoulderZoneLabel(m_shoulderZone));

				NotifyShoulderHolsterUnequipSuppress(GameHandToVRControllerIsLeft(m_isLeftGameHand), m_proxyFormId);

				if (m_isLeftGameHand && leftList)
				{
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, leftList, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
				}
				else if (!m_isLeftGameHand && rightList)
				{
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, proxyForm, rightList, 1, GetRightHandSlot(), true, true, true, false, nullptr);
				}
				else
				{
					ClearPendingShoulderHolster("proxy worn list missing");
				}
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		class ShoulderHolsterRealShieldTask : public TaskDelegate
		{
		public:
			int m_shoulderZone = 0;
			bool m_isLeftGameHand = false;
			UInt32 m_shieldFormId = 0;

			ShoulderHolsterRealShieldTask(int shoulderZone, bool isLeftGameHand, UInt32 shieldFormId)
				: m_shoulderZone(shoulderZone)
				, m_isLeftGameHand(isLeftGameHand)
				, m_shieldFormId(shieldFormId)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(ShoulderHolsterRealShieldTask);
				PlayerCharacter* player = *g_thePlayer;
				if (!player)
				{
					return;
				}

				Actor* actor = player;
				TESForm* equipped = player->GetEquippedObject(m_isLeftGameHand);
				if (!equipped || equipped->formID != m_shieldFormId)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - shield %08X no longer worn on %s off hand",
						m_shieldFormId, m_isLeftGameHand ? "LEFT" : "RIGHT");
					return;
				}

				if (s_pendingHolster.active)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - another holster is already in progress");
					return;
				}

				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!equipMan)
				{
					return;
				}

				ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
					actor->extraData.GetByType(kExtraData_ContainerChanges));
				if (!containerChanges || !containerChanges->data)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - no container changes for shield %08X", m_shieldFormId);
					return;
				}

				TESForm* shieldForm = LookupFormByID(m_shieldFormId);
				if (!shieldForm)
				{
					return;
				}

				InventoryEntryData* entryData = containerChanges->data->FindItemEntry(shieldForm);
				if (!entryData)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - shield %08X not in inventory", m_shieldFormId);
					return;
				}

				// Shields are armor: worn extras are often on the "right" list regardless of visual hand.
				BaseExtraList* rightList = nullptr;
				BaseExtraList* leftList = nullptr;
				entryData->GetExtraWornBaseLists(&rightList, &leftList);
				LOG_INFO("Weapon Unlocked VR: [shoulder] off-hand shield %08X wornRight=%d wornLeft=%d",
					m_shieldFormId, rightList != nullptr, leftList != nullptr);

				bool didUnequip = false;

				NotifyShoulderHolsterUnequipSuppress(GameHandToVRControllerIsLeft(m_isLeftGameHand), m_shieldFormId);

				if (rightList)
				{
					BSExtraData* cannotWear = rightList->GetByType(kExtraData_CannotWear);
					if (cannotWear)
					{
						rightList->Remove(kExtraData_CannotWear, cannotWear);
					}

					LOG_INFO("Weapon Unlocked VR: [shoulder] unequipping off-hand shield %08X for %s shoulder holster (worn right list)",
						m_shieldFormId, ShoulderZoneLabel(m_shoulderZone));
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, shieldForm, rightList, 1, GetRightHandSlot(), true, true, true, false, nullptr);
					didUnequip = true;
				}

				if (leftList)
				{
					BSExtraData* cannotWear = leftList->GetByType(kExtraData_CannotWear);
					if (cannotWear)
					{
						leftList->Remove(kExtraData_CannotWear, cannotWear);
					}

					LOG_INFO("Weapon Unlocked VR: [shoulder] unequipping off-hand shield %08X for %s shoulder holster (worn left list)",
						m_shieldFormId, ShoulderZoneLabel(m_shoulderZone));
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, shieldForm, leftList, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
					didUnequip = true;
				}

				if (!didUnequip)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - shield %08X is not worn", m_shieldFormId);
					return;
				}

				UInt32& slot = ShoulderSlotRef(m_shoulderZone);
				if (slot != 0 && slot != m_shieldFormId)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] replacing holstered item %08X with %08X on %s shoulder",
						slot, m_shieldFormId, ShoulderZoneLabel(m_shoulderZone));
				}
				slot = m_shieldFormId;
				MarkShoulderHolsterComplete(m_shoulderZone);
				LOG_INFO("Weapon Unlocked VR: [shoulder] holstered off-hand shield %08X on %s shoulder (item remains in inventory; cache kept until replaced)",
					m_shieldFormId, ShoulderZoneLabel(m_shoulderZone));
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		class ShoulderHolsterRealRangedTask : public TaskDelegate
		{
		public:
			int m_shoulderZone = 0;
			bool m_isLeftGameHand = false;
			UInt32 m_weaponFormId = 0;

			ShoulderHolsterRealRangedTask(int shoulderZone, bool isLeftGameHand, UInt32 weaponFormId)
				: m_shoulderZone(shoulderZone)
				, m_isLeftGameHand(isLeftGameHand)
				, m_weaponFormId(weaponFormId)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(ShoulderHolsterRealRangedTask);
				PlayerCharacter* player = *g_thePlayer;
				if (!player)
				{
					return;
				}

				Actor* actor = player;
				TESForm* weaponForm = LookupFormByID(m_weaponFormId);
				if (!weaponForm || !IsHeldHolsterWeaponWornOnEitherHand(player, weaponForm))
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - %s %08X no longer worn",
						DirectHolsterWeaponLabel(weaponForm), m_weaponFormId);
					return;
				}

				if (s_pendingHolster.active)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - another holster is already in progress");
					return;
				}

				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!equipMan)
				{
					return;
				}

				ExtraContainerChanges* containerChanges = static_cast<ExtraContainerChanges*>(
					actor->extraData.GetByType(kExtraData_ContainerChanges));
				BaseExtraList* rightList = nullptr;
				BaseExtraList* leftList = nullptr;
				if (containerChanges && containerChanges->data)
				{
					InventoryEntryData* entryData = containerChanges->data->FindItemEntry(weaponForm);
					if (entryData)
					{
						entryData->GetExtraWornBaseLists(&rightList, &leftList);
					}
				}

				const char* weaponLabel = DirectHolsterWeaponLabel(weaponForm);
				LOG_INFO("Weapon Unlocked VR: [shoulder] unequipping %s %08X for %s shoulder holster (wornRight=%d wornLeft=%d, tracked %s hand)",
					weaponLabel, m_weaponFormId, ShoulderZoneLabel(m_shoulderZone),
					rightList != nullptr, leftList != nullptr,
					m_isLeftGameHand ? "LEFT" : "RIGHT");

				NotifyShoulderHolsterUnequipSuppress(GameHandToVRControllerIsLeft(m_isLeftGameHand), m_weaponFormId);

				bool didUnequip = false;
				if (rightList)
				{
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, weaponForm, rightList, 1, GetRightHandSlot(), true, true, true, false, nullptr);
					didUnequip = true;
				}
				if (leftList)
				{
					CALL_MEMBER_FN(equipMan, UnequipItem)(actor, weaponForm, leftList, 1, GetLeftHandSlot(), true, true, true, false, nullptr);
					didUnequip = true;
				}

				if (!didUnequip)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holster aborted - %s %08X worn list missing (wornRight=%d wornLeft=%d)",
						weaponLabel, m_weaponFormId, rightList != nullptr, leftList != nullptr);
					return;
				}

				UInt32& slot = ShoulderSlotRef(m_shoulderZone);
				if (slot != 0 && slot != m_weaponFormId)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] replacing holstered item %08X with %08X on %s shoulder",
						slot, m_weaponFormId, ShoulderZoneLabel(m_shoulderZone));
				}
				slot = m_weaponFormId;
				MarkShoulderHolsterComplete(m_shoulderZone);
				LOG_INFO("Weapon Unlocked VR: [shoulder] holstered %s %08X on %s shoulder (item remains in inventory; cache kept until replaced)",
					weaponLabel, m_weaponFormId, ShoulderZoneLabel(m_shoulderZone));
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		bool IsHandSlotEmpty(PlayerCharacter* player, bool isLeftGameHand)
		{
			return player && !player->GetEquippedObject(isLeftGameHand);
		}

		bool IsHolsterEligibleRealOffHandShield(TESForm* equipped, bool isLeftGameHand)
		{
			if (!equipped || IsMainHandGameHand(isLeftGameHand))
			{
				return false;
			}
			if (equipped->formID == GetProxyShieldWeaponFormId())
			{
				return false;
			}
			return IsPlayerShieldForm(equipped);
		}

		// Match spellwheel/vanilla initial equip slots so proxy conversion handlers run; ranged weapons
		// equip to the hand that is drawing from the shoulder zone.
		BGSEquipSlot* GetShoulderDrawEquipSlot(TESForm* form, bool isLeftGameHand)
		{
			if (form && form->formType == kFormType_Armor)
			{
				const bool offHandIsLeftGameHand = !IsMainHandGameHand(true);
				return offHandIsLeftGameHand ? GetLeftHandSlot() : GetRightHandSlot();
			}

			if (IsDirectHolsterWeaponForm(form))
			{
				return isLeftGameHand ? GetLeftHandSlot() : GetRightHandSlot();
			}

			const bool mainHandIsLeftGameHand = IsMainHandGameHand(true);
			return mainHandIsLeftGameHand ? GetLeftHandSlot() : GetRightHandSlot();
		}

		const char* HolsterReadyItemLabel(TESForm* equipped, bool isLeftGameHand)
		{
			if (!equipped)
			{
				return "weapon";
			}
			if (IsHolsterEligibleRealOffHandShield(equipped, isLeftGameHand))
			{
				return "shield";
			}
			if (IsHolsterEligibleRealHeldWeapon(equipped, isLeftGameHand))
			{
				return DirectHolsterWeaponLabel(equipped);
			}
			return "weapon";
		}

		NiAVObject* GetTrackedHandNode(PlayerCharacter* player, bool isLeftGameHand, HolsterTrackMode trackMode, TESForm* equippedForm)
		{
			if (!player)
			{
				return nullptr;
			}

			UInt32 nodeIdx = isLeftGameHand ? PlayerCharacter::kNode_LeftHandBone : PlayerCharacter::kNode_RightHandBone;
			if (trackMode == HolsterTrackMode::ProxyWeapon)
			{
				nodeIdx = isLeftGameHand
					? PlayerCharacter::kNode_LeftMeleeWeaponOffsetNode
					: PlayerCharacter::kNode_RightMeleeWeaponOffsetNode;
			}
			else if (trackMode == HolsterTrackMode::RealShield)
			{
				nodeIdx = isLeftGameHand
					? PlayerCharacter::kNode_LeftShieldOffsetNode
					: PlayerCharacter::kNode_RightShieldOffsetNode;
			}
			else if (trackMode == HolsterTrackMode::RealRanged)
			{
				if (IsCrossbowForm(equippedForm))
				{
					nodeIdx = isLeftGameHand
						? PlayerCharacter::kNode_LeftCrossbowOffsetNode
						: PlayerCharacter::kNode_RightCrossbowOffsetNode;
				}
				else if (IsPlayerStaffForm(equippedForm))
				{
					nodeIdx = isLeftGameHand
						? PlayerCharacter::kNode_LeftStaffWeaponOffsetNode
						: PlayerCharacter::kNode_RightStaffWeaponOffsetNode;
				}
				else
				{
					nodeIdx = isLeftGameHand
						? PlayerCharacter::kNode_LeftWeaponOffsetNode
						: PlayerCharacter::kNode_RightWeaponOffsetNode;
				}
			}

			NiAVObject* node = player->nodeList[nodeIdx];
			if (!node && trackMode == HolsterTrackMode::RealRanged)
			{
				const UInt32 controllerIdx = isLeftGameHand
					? PlayerCharacter::kNode_LeftControllerNode
					: PlayerCharacter::kNode_RightControllerNode;
				node = player->nodeList[controllerIdx];
			}
			if (!node && trackMode == HolsterTrackMode::RealRanged)
			{
				nodeIdx = isLeftGameHand ? PlayerCharacter::kNode_LeftHandBone : PlayerCharacter::kNode_RightHandBone;
				node = player->nodeList[nodeIdx];
			}

			return node;
		}

		void ClearShoulderSlot(int shoulderZone, const char* reason)
		{
			UInt32& slot = ShoulderSlotRef(shoulderZone);
			if (slot != 0)
			{
				LOG_INFO("Weapon Unlocked VR: [shoulder] cleared %s shoulder cache %08X (%s)",
					ShoulderZoneLabel(shoulderZone), slot, reason ? reason : "unknown");
				slot = 0;
			}
		}

		// True if the player still owns the cached holster item (inventory count or currently worn).
		bool IsCachedHolsterItemAvailable(Actor* actor, TESForm* form)
		{
			if (!actor || !form)
			{
				return false;
			}
			if (IsItemInInventory(actor, form))
			{
				return true;
			}

			PlayerCharacter* player = DYNAMIC_CAST(actor, Actor, PlayerCharacter);
			if (!player)
			{
				return false;
			}

			return player->GetEquippedObject(true) == form || player->GetEquippedObject(false) == form;
		}

		class ShoulderHolsterDrawTask : public TaskDelegate
		{
		public:
			int m_shoulderZone = 0;
			bool m_isLeftGameHand = false;
			bool m_vrControllerIsLeft = false;
			UInt32 m_formId = 0;

			ShoulderHolsterDrawTask(int shoulderZone, bool isLeftGameHand, bool vrControllerIsLeft, UInt32 formId)
				: m_shoulderZone(shoulderZone)
				, m_isLeftGameHand(isLeftGameHand)
				, m_vrControllerIsLeft(vrControllerIsLeft)
				, m_formId(formId)
			{
			}

			virtual void Run() override
			{
				WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(ShoulderHolsterDrawTask);
				PlayerCharacter* player = *g_thePlayer;
				if (!player)
				{
					return;
				}

				Actor* actor = player;
				if (!IsHandSlotEmpty(player, m_isLeftGameHand))
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] draw aborted - %s hand is no longer empty",
						m_isLeftGameHand ? "LEFT" : "RIGHT");
					return;
				}

				const UInt32 cachedId = ShoulderSlotRef(m_shoulderZone);
				if (cachedId == 0 || cachedId != m_formId)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] draw aborted - %s shoulder cache changed (wanted %08X, have %08X)",
						ShoulderZoneLabel(m_shoulderZone), m_formId, cachedId);
					return;
				}

				TESForm* form = LookupFormByID(m_formId);
				if (!form || !IsCachedHolsterItemAvailable(actor, form))
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] draw aborted - holstered item %08X not available (cache kept on %s shoulder)",
						m_formId, ShoulderZoneLabel(m_shoulderZone));
					return;
				}

				if (!IsItemInInventory(actor, form))
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] draw aborted - holstered item %08X not free in inventory (cache kept on %s shoulder)",
						m_formId, ShoulderZoneLabel(m_shoulderZone));
					return;
				}

				EquipManager* equipMan = EquipManager::GetSingleton();
				if (!equipMan)
				{
					return;
				}

				SetShoulderHolsterDrawEquipIntent(m_vrControllerIsLeft, m_formId);
				BGSEquipSlot* slot = GetShoulderDrawEquipSlot(form, m_isLeftGameHand);

				LOG_INFO("Weapon Unlocked VR: [shoulder] drawing %08X from %s shoulder via spellwheel equip pipeline (VR controller %s)",
					m_formId, ShoulderZoneLabel(m_shoulderZone), m_vrControllerIsLeft ? "LEFT" : "RIGHT");

				CALL_MEMBER_FN(equipMan, EquipItem)(actor, form, nullptr, 1, slot, true, false, false, nullptr);
			}

			virtual void Dispose() override
			{
				delete this;
			}
		};

		void RequestShoulderDrawToHand(int shoulderZone, bool isLeftGameHand, bool vrControllerIsLeft, UInt32 holsteredFormId)
		{
			if (!IsShoulderHolsterSystemEnabled() || !g_task || shoulderZone == 0 || holsteredFormId == 0)
			{
				return;
			}

			if (s_pendingHolster.active)
			{
				LOG_INFO("Weapon Unlocked VR: [shoulder] draw request ignored - holster operation in progress");
				return;
			}

			if (IsShoulderDrawGuardActive(shoulderZone))
			{
				LOG_INFO("Weapon Unlocked VR: [shoulder] draw request ignored - %s shoulder draw guard (%.1fs remaining)",
					ShoulderZoneLabel(shoulderZone), ShoulderDrawGuardRemainingSeconds(shoulderZone));
				return;
			}

			if (!IsHandSlotEmpty(*g_thePlayer, isLeftGameHand))
			{
				LOG_INFO("Weapon Unlocked VR: [shoulder] draw request ignored - %s hand is not empty",
					isLeftGameHand ? "LEFT" : "RIGHT");
				return;
			}

			LOG_INFO("Weapon Unlocked VR: [shoulder] draw requested (%s shoulder -> %s hand, VR controller %s, item %08X)",
				ShoulderZoneLabel(shoulderZone), isLeftGameHand ? "LEFT" : "RIGHT",
				vrControllerIsLeft ? "LEFT" : "RIGHT", holsteredFormId);

			g_task->AddTask(new ShoulderHolsterDrawTask(shoulderZone, isLeftGameHand, vrControllerIsLeft, holsteredFormId));
		}

		void RequestShoulderHolsterFromHand(int shoulderZone, bool isLeftGameHand, UInt32 equippedFormId)
		{
			if (!IsShoulderHolsterSystemEnabled() || !g_task || shoulderZone == 0 || equippedFormId == 0)
			{
				return;
			}

			if (s_pendingHolster.active)
			{
				LOG_INFO("Weapon Unlocked VR: [shoulder] holster request ignored - holster already in progress");
				return;
			}

			TESForm* equippedForm = LookupFormByID(equippedFormId);
			if (IsHolsterEligibleRealOffHandShield(equippedForm, isLeftGameHand))
			{
				LOG_INFO("Weapon Unlocked VR: [shoulder] holster requested (%s off hand -> %s shoulder, shield %08X)",
					isLeftGameHand ? "LEFT" : "RIGHT", ShoulderZoneLabel(shoulderZone), equippedFormId);
				g_task->AddTask(new ShoulderHolsterRealShieldTask(shoulderZone, isLeftGameHand, equippedFormId));
				return;
			}

			if (IsHolsterEligibleRealHeldWeapon(equippedForm, isLeftGameHand))
			{
				const char* weaponLabel = DirectHolsterWeaponLabel(equippedForm);
				LOG_INFO("Weapon Unlocked VR: [shoulder] holster requested (%s hand -> %s shoulder, %s %08X)",
					isLeftGameHand ? "LEFT" : "RIGHT", ShoulderZoneLabel(shoulderZone), weaponLabel, equippedFormId);
				g_task->AddTask(new ShoulderHolsterRealRangedTask(shoulderZone, isLeftGameHand, equippedFormId));
				return;
			}

			if (!IsHolsterEligibleProxyForm(equippedFormId))
			{
				LOG_INFO("Weapon Unlocked VR: [shoulder] holster request failed - item %08X is not holster-eligible", equippedFormId);
				return;
			}

			UInt32 originalFormId = 0;
			if (equippedFormId == GetProxyShieldWeaponFormId())
			{
				originalFormId = GetActiveShieldProxyOriginalFormId();
			}
			else
			{
				originalFormId = GetActive2HProxyOriginalFormId(equippedFormId);
			}

			if (originalFormId == 0)
			{
				LOG_INFO("Weapon Unlocked VR: [shoulder] holster request failed - no original item tracked for proxy %08X", equippedFormId);
				return;
			}

			LOG_INFO("Weapon Unlocked VR: [shoulder] holster requested (%s hand -> %s shoulder, original %08X)",
				isLeftGameHand ? "LEFT" : "RIGHT", ShoulderZoneLabel(shoulderZone), originalFormId);

			g_task->AddTask(new ShoulderHolsterUnequipTask(shoulderZone, isLeftGameHand, equippedFormId, originalFormId));
		}

		void HandleShoulderZoneFeedback(
			bool isLeftGameHand,
			HandHolsterState& state,
			int zone,
			float zoneDist,
			bool holsterMode,
			UInt32 holsteredFormId,
			TESForm* equippedHolsterItem,
			const std::chrono::steady_clock::time_point& now)
		{
			const bool vrControllerIsLeft = GameHandToVRControllerIsLeft(isLeftGameHand);
			const unsigned short hapticDuration = static_cast<unsigned short>(shoulderHapticDurationUs);

			bool triggerDown = false;
			const bool haveControllerState = GetControllerTrigger(vrControllerIsLeft, triggerDown);

			if (zone != state.currentZone)
			{
				if (zone != 0)
				{
					state.zoneEnteredAt = now;
					state.zoneDwellLogged = false;
				}
				else
				{
					state.zoneEnteredAt = {};
					state.zoneDwellLogged = false;
					state.triggerWasDown = false;
				}
				state.currentZone = zone;
			}

			const bool dwellSatisfied = IsShoulderZoneDwellSatisfied(state, now);
			if (zone != 0 && dwellSatisfied && !state.zoneDwellLogged)
			{
				if (holsterMode)
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] %s ready to holster (%s hand, %s shoulder, dist=%.1f, trigger=%s)",
						HolsterReadyItemLabel(equippedHolsterItem, isLeftGameHand),
						isLeftGameHand ? "LEFT" : "RIGHT",
						zone == 1 ? "LEFT" : "RIGHT",
						zoneDist,
						haveControllerState ? ButtonStateLabel(triggerDown) : "unknown");
				}
				else
				{
					LOG_INFO("Weapon Unlocked VR: [shoulder] holstered item ready to draw (%s hand, %s shoulder, item=%08X, dist=%.1f, trigger=%s)",
						isLeftGameHand ? "LEFT" : "RIGHT",
						zone == 1 ? "LEFT" : "RIGHT",
						holsteredFormId,
						zoneDist,
						haveControllerState ? ButtonStateLabel(triggerDown) : "unknown");
				}
				state.zoneDwellLogged = true;
				state.lastHaptic = now;
				TriggerHandHaptic(vrControllerIsLeft, hapticDuration);
			}

			if (zone != 0 && haveControllerState)
			{
				const bool triggerPressed = triggerDown && !state.triggerWasDown;
				const bool triggerReleased = !triggerDown && state.triggerWasDown;
				const bool heldWeaponHolsterItem = holsterMode && equippedHolsterItem
					&& IsHolsterEligibleRealHeldWeapon(equippedHolsterItem, isLeftGameHand);
				const bool holsterInput = triggerPressed || (heldWeaponHolsterItem && triggerReleased);
				if (holsterInput)
				{
					if (!dwellSatisfied)
					{
						LOG_INFO("Weapon Unlocked VR: [shoulder] holster/draw input ignored - %s shoulder dwell (%.1fs remaining)",
							ShoulderZoneLabel(zone), ShoulderZoneDwellRemainingSeconds(state, now));
					}
					else if (holsterMode && equippedHolsterItem)
					{
						LOG_INFO("Weapon Unlocked VR: [shoulder] holster input (%s hand, %s shoulder): %s -> holstering",
							isLeftGameHand ? "LEFT" : "RIGHT",
							zone == 1 ? "LEFT" : "RIGHT",
							triggerPressed ? "trigger pressed" : "trigger released (held weapon)");
						RequestShoulderHolsterFromHand(zone, isLeftGameHand, equippedHolsterItem->formID);
					}
					else if (!holsterMode && holsteredFormId != 0)
					{
						LOG_INFO("Weapon Unlocked VR: [shoulder] draw input (%s hand, %s shoulder): trigger pressed -> drawing %08X",
							isLeftGameHand ? "LEFT" : "RIGHT",
							zone == 1 ? "LEFT" : "RIGHT",
							holsteredFormId);
						RequestShoulderDrawToHand(zone, isLeftGameHand, vrControllerIsLeft, holsteredFormId);
					}
				}

				state.triggerWasDown = triggerDown;
			}

			if (zone != 0 && dwellSatisfied && now - state.lastHaptic >= std::chrono::milliseconds(shoulderHapticIntervalMs))
			{
				state.lastHaptic = now;
				TriggerHandHaptic(vrControllerIsLeft, hapticDuration);
			}
		}

		void PollOneHandHolster(
			PlayerCharacter* player,
			bool isLeftGameHand,
			HandHolsterState& state,
			const NiPoint3& hmdPos,
			const NiPoint3& forward,
			const NiPoint3& right,
			const NiPoint3& up,
			const std::chrono::steady_clock::time_point& now)
		{
			TESForm* equipped = player->GetEquippedObject(isLeftGameHand);
			const HeldWeaponHolsterContext heldCtx = ResolveHeldWeaponHolsterContext(player, isLeftGameHand);
			const bool holdingRealHeldWeapon = heldCtx.active && !ShouldSkipDuplicateHeldWeaponHolsterPoll(player, isLeftGameHand);
			if (holdingRealHeldWeapon)
			{
				equipped = heldCtx.weapon;
			}

			const bool holdingProxy = equipped && IsHolsterEligibleProxyForm(equipped->formID);
			const bool holdingRealOffHandShield = IsHolsterEligibleRealOffHandShield(equipped, isLeftGameHand);
			const bool holsterEligible = holdingProxy || holdingRealOffHandShield || holdingRealHeldWeapon;
			const bool handEmpty = IsHandSlotEmpty(player, isLeftGameHand);

			if (!holsterEligible && !handEmpty)
			{
				ClearShoulderZoneTrackingState(state);
				return;
			}

			HolsterTrackMode trackMode = HolsterTrackMode::EmptyHandBone;
			if (holdingProxy)
			{
				trackMode = HolsterTrackMode::ProxyWeapon;
			}
			else if (holdingRealOffHandShield)
			{
				trackMode = HolsterTrackMode::RealShield;
			}
			else if (holdingRealHeldWeapon)
			{
				trackMode = HolsterTrackMode::RealRanged;
			}

			const bool trackLeftGameHand = holdingRealHeldWeapon ? heldCtx.trackLeftGameHand : isLeftGameHand;
			NiAVObject* handNode = GetTrackedHandNode(player, trackLeftGameHand, trackMode, equipped);
			if (!handNode)
			{
				return;
			}

			const NiPoint3 handPos = handNode->m_worldTransform.pos;

			auto shoulderCenter = [&](float sideSign) -> NiPoint3 {
				return hmdPos
					+ right * (shoulderOffsetSide * sideSign)
					+ forward * shoulderOffsetForward
					+ up * shoulderOffsetVertical;
			};
			const NiPoint3 leftCenter = shoulderCenter(-1.0f);
			const NiPoint3 rightCenter = shoulderCenter(1.0f);
			const float distLeft = magnitude(handPos - leftCenter);
			const float distRight = magnitude(handPos - rightCenter);

			int zone = 0;
			float zoneDist = 0.0f;
			if (distLeft <= shoulderRadius && distLeft <= distRight)
			{
				zone = 1;
				zoneDist = distLeft;
			}
			else if (distRight <= shoulderRadius)
			{
				zone = 2;
				zoneDist = distRight;
			}

			if (zone == 0)
			{
				if (state.currentZone != 0)
				{
					ClearShoulderZoneTrackingState(state);
				}
				return;
			}

			if (holsterEligible)
			{
				HandleShoulderZoneFeedback(isLeftGameHand, state, zone, zoneDist, true, 0, equipped, now);
				return;
			}

			const UInt32 holsteredFormId = ShoulderSlotRef(zone);
			if (holsteredFormId == 0 || IsShoulderDrawGuardActive(zone))
			{
				if (state.currentZone != 0)
				{
					ClearShoulderZoneTrackingState(state);
				}
				return;
			}

			HandleShoulderZoneFeedback(isLeftGameHand, state, zone, zoneDist, false, holsteredFormId, nullptr, now);
		}
	}

	void PollShoulderHolsters()
	{
		if (!IsShoulderHolsterSystemEnabled())
		{
			s_leftGameHand.currentZone = 0;
			s_rightGameHand.currentZone = 0;
			return;
		}

		PlayerCharacter* player = *g_thePlayer;
		if (!player)
		{
			s_leftGameHand.currentZone = 0;
			s_rightGameHand.currentZone = 0;
			return;
		}

		// Backup guard: no holster zone feedback (controller reads, haptics, holster/draw tasks) while
		// a menu has taken over controller input. Controller reads already come from the cache.
		if (IsInputCapturingMenuOpen())
		{
			s_leftGameHand.currentZone = 0;
			s_rightGameHand.currentZone = 0;
			return;
		}

		NiAVObject* hmd = player->nodeList[PlayerCharacter::kNode_HmdNode];
		if (!hmd)
		{
			return;
		}

		// Body-yaw frame anchored to the HMD: forward = HMD look direction (horizontal), up = world +Z,
		// right = forward x up (points to the player's right). Using yaw-only keeps the shoulder zones
		// pinned to the body rather than swinging around when the head pitches/rolls.
		NiPoint3 forward;
		if (!HorizontalUnit(NodeAxisWorld(hmd->m_worldTransform.rot, 1), forward))
		{
			return;
		}
		const NiPoint3 up(0.0f, 0.0f, 1.0f);
		NiPoint3 right = crossProduct(forward, up);
		const float rightLen = magnitude(right);
		if (rightLen < 0.0001f)
		{
			return;
		}
		right = right / rightLen;

		const NiPoint3 hmdPos = hmd->m_worldTransform.pos;
		const auto now = std::chrono::steady_clock::now();

		PollOneHandHolster(player, true, s_leftGameHand, hmdPos, forward, right, up, now);
		PollOneHandHolster(player, false, s_rightGameHand, hmdPos, forward, right, up, now);
	}

	bool IsShoulderHolsterPendingForProxy(UInt32 proxyFormId)
	{
		if (!IsShoulderHolsterSystemEnabled())
		{
			return false;
		}
		return s_pendingHolster.active && s_pendingHolster.proxyFormId == proxyFormId;
	}

	bool ShouldFinalizeAsShoulderHolster(UInt32 restoredFormId, int* outShoulderZone)
	{
		if (!IsShoulderHolsterSystemEnabled())
		{
			return false;
		}
		if (!s_pendingHolster.active || s_pendingHolster.originalFormId != restoredFormId || !outShoulderZone)
		{
			return false;
		}
		*outShoulderZone = s_pendingHolster.shoulderZone;
		return true;
	}

	void FinalizeShoulderHolsterRestore(Actor* /*actor*/, UInt32 restoredFormId, int shoulderZone)
	{
		if (restoredFormId == 0 || (shoulderZone != 1 && shoulderZone != 2))
		{
			ClearPendingShoulderHolster("invalid finalize args");
			return;
		}

		UInt32& slot = ShoulderSlotRef(shoulderZone);
		if (slot != 0 && slot != restoredFormId)
		{
			LOG_INFO("Weapon Unlocked VR: [shoulder] replacing holstered item %08X with %08X on %s shoulder",
				slot, restoredFormId, ShoulderZoneLabel(shoulderZone));
		}

		slot = restoredFormId;
		MarkShoulderHolsterComplete(shoulderZone);
		ClearPendingShoulderHolster("holster complete");
		LOG_INFO("Weapon Unlocked VR: [shoulder] holstered %08X on %s shoulder (item remains in inventory; cache kept until replaced)",
			restoredFormId, ShoulderZoneLabel(shoulderZone));
	}

	UInt32 GetShoulderHolsterCachedFormId(int shoulderZone)
	{
		if (shoulderZone == 1)
		{
			return s_leftShoulderFormId;
		}
		if (shoulderZone == 2)
		{
			return s_rightShoulderFormId;
		}
		return 0;
	}

	void ShoulderHolsterWriteSaveRecord(SKSESerializationInterface* intfc)
	{
		if (!intfc)
		{
			return;
		}
		if (intfc->OpenRecord(kShoulderHolsterRecordType, kShoulderHolsterRecordVersion))
		{
			const UInt32 ids[2] = { s_leftShoulderFormId, s_rightShoulderFormId };
			intfc->WriteRecordData(ids, sizeof(ids));
			LOG_INFO("Weapon Unlocked VR: [shoulder][save] persisted holsters L=%08X R=%08X", ids[0], ids[1]);
		}
	}

	bool ShoulderHolsterHandleLoadRecord(SKSESerializationInterface* intfc, UInt32 type, UInt32 length)
	{
		if (type != kShoulderHolsterRecordType || !intfc)
		{
			return false;
		}

		UInt32 savedIds[2] = { 0, 0 };
		if (length >= sizeof(savedIds) && intfc->ReadRecordData(savedIds, sizeof(savedIds)) == sizeof(savedIds))
		{
			UInt32 resolvedLeft = 0;
			UInt32 resolvedRight = 0;
			if (savedIds[0] != 0)
			{
				intfc->ResolveFormId(savedIds[0], &resolvedLeft);
			}
			if (savedIds[1] != 0)
			{
				intfc->ResolveFormId(savedIds[1], &resolvedRight);
			}
			s_leftShoulderFormId = resolvedLeft;
			s_rightShoulderFormId = resolvedRight;
			LOG_INFO("Weapon Unlocked VR: [shoulder][load] recovered holsters L=%08X (saved %08X) R=%08X (saved %08X)",
				resolvedLeft, savedIds[0], resolvedRight, savedIds[1]);
		}
		return true;
	}

	void ShoulderHolsterResetPersisted()
	{
		s_leftShoulderFormId = 0;
		s_rightShoulderFormId = 0;
		s_leftShoulderHolsterTime = {};
		s_rightShoulderHolsterTime = {};
		ClearPendingShoulderHolster("revert/load reset");
	}

	void SetupShoulderHolster()
	{
		if (IsFalseEdgeVRPresent())
		{
			LOG_INFO("Weapon Unlocked VR: FalseEdgeVR FOUND in load order - DISABLING custom shoulder holsters (VRIK shoulder slots 11/12 left enabled).");
			return;
		}

		if (shoulderHolsterEnable)
		{
			LOG_INFO("Weapon Unlocked VR: FalseEdgeVR NOT found in load order - custom shoulder holsters enabled.");
		}
	}

	bool IsShoulderHolsterSystemEnabled()
	{
		return shoulderHolsterEnable != 0 && !IsFalseEdgeVRPresent();
	}
}
