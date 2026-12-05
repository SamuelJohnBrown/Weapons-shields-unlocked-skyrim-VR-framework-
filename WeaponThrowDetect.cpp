#include "WeaponThrowDetect.h"

#include "config.h"
#include "MenuSafety.h"
#include "Engine.h"
#include "ShoulderHolster.h"
#include "ShieldMainHandLog.h"
#include "2hWeaponsEitherHand.h"

#include "skse64/GameAPI.h"
#include "skse64/GameReferences.h"
#include "skse64/GameObjects.h"
#include "skse64/GameForms.h"
#include "skse64/GameEvents.h"
#include "skse64/GameRTTI.h"
#include "skse64/NiNodes.h"
#include "skse64/gamethreads.h"

#include <chrono>
#include <cmath>

namespace BarebonesVR
{
	extern SKSETaskInterface* g_task;

	namespace
	{
		UInt32 s_throwReEquipRedirectProxyFormId = 0;

		bool VRControllerToGameHandIsLeft(bool vrControllerIsLeft)
		{
			return (leftHandedMode != 0) ? !vrControllerIsLeft : vrControllerIsLeft;
		}

		const char* GetFormDisplayName(TESForm* form)
		{
			if (!form)
			{
				return "<null>";
			}
			TESFullName* fullName = DYNAMIC_CAST(form, TESForm, TESFullName);
			if (fullName)
			{
				const char* nm = fullName->GetName();
				if (nm && nm[0] != '\0')
				{
					return nm;
				}
			}
			return "<unnamed>";
		}

		bool IsProxyWeaponOrShieldForm(UInt32 formId)
		{
			if (formId == 0)
			{
				return false;
			}
			if (formId == GetProxyShieldWeaponFormId())
			{
				return true;
			}
			return IsManaged2HProxyForm(formId);
		}

		bool IsModTriggeredProxyUnequip(UInt32 proxyFormId)
		{
			if (IsShoulderHolsterPendingForProxy(proxyFormId))
			{
				return true;
			}
			if (proxyFormId == GetProxyShieldWeaponFormId() && IsInternalShieldProxyUnequipExpected())
			{
				return true;
			}
			if (IsManaged2HProxyForm(proxyFormId) && IsInternal2HProxyUnequipExpected(proxyFormId))
			{
				return true;
			}
			if (s_throwReEquipRedirectProxyFormId == proxyFormId)
			{
				return true;
			}
			return false;
		}

		UInt32 ResolveOriginalFormId(UInt32 proxyFormId)
		{
			if (proxyFormId == GetProxyShieldWeaponFormId())
			{
				const UInt32 original = GetActiveShieldProxyOriginalFormId();
				return original != 0 ? original : proxyFormId;
			}
			if (IsManaged2HProxyForm(proxyFormId))
			{
				const UInt32 original = GetActive2HProxyOriginalFormId(proxyFormId);
				return original != 0 ? original : proxyFormId;
			}
			return proxyFormId;
		}

		NiAVObject* GetTrackedThrowNode(PlayerCharacter* player, bool vrControllerIsLeft)
		{
			if (!player)
			{
				return nullptr;
			}

			const UInt32 weaponIdx = vrControllerIsLeft
				? PlayerCharacter::kNode_LeftMeleeWeaponOffsetNode
				: PlayerCharacter::kNode_RightMeleeWeaponOffsetNode;
			const UInt32 controllerIdx = vrControllerIsLeft
				? PlayerCharacter::kNode_LeftControllerNode
				: PlayerCharacter::kNode_RightControllerNode;

			NiAVObject* node = player->nodeList[weaponIdx];
			if (!node)
			{
				node = player->nodeList[controllerIdx];
			}
			return node;
		}

		struct HandThrowMotion
		{
			NiPoint3 prevPos{};
			std::chrono::steady_clock::time_point prevTime{};
			bool havePrevSample = false;
			float prevSpeed = 0.0f;
			int consecutiveFastFrames = 0;
			float peakSpeedInBurst = 0.0f;
			std::chrono::steady_clock::time_point throwBurstAt{};
		};

		HandThrowMotion s_leftHand;
		HandThrowMotion s_rightHand;

		struct HolsterSuppressEntry
		{
			bool active = false;
			bool vrControllerIsLeft = false;
			UInt32 formId = 0;
			std::chrono::steady_clock::time_point until{};
		};

		HolsterSuppressEntry s_holsterSuppress;

		// Swap Drop trigger-hold drop: the proxy unequip looks like a throw (fast controller motion
		// during the hold), but SDHR already PlaceAtMe'd the world drop. Suppress throw handling so
		// we don't arm delayed restore / catch re-equip and race SDHR's inventory purge.
		struct SwapDropDropSuppress
		{
			UInt32 proxyFormId = 0;
			std::chrono::steady_clock::time_point until{};
		};

		SwapDropDropSuppress s_swapDropDropSuppress;

		struct PendingThrowProxyRestore
		{
			UInt32 proxyFormId = 0;
			UInt32 originalFormId = 0;
			UInt32 actorFormId = 0;
			bool throwVrControllerIsLeft = false;
			bool throwIntendedMainHand = false;
			std::chrono::steady_clock::time_point throwAt{};
		};

		PendingThrowProxyRestore s_pendingThrowRestore;

		void ResetThrowBurst(HandThrowMotion& motion);

		bool IsWithinProxyThrowCatchWindow()
		{
			if (s_pendingThrowRestore.proxyFormId == 0 || weaponThrowProxyRemovalDelayMs <= 0)
			{
				return false;
			}

			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
				std::chrono::steady_clock::now() - s_pendingThrowRestore.throwAt);
			return elapsed.count() < weaponThrowProxyRemovalDelayMs;
		}

		void NotifyProxyThrowUnequip(UInt32 proxyFormId, UInt32 originalFormId, bool vrControllerIsLeft)
		{
			s_pendingThrowRestore.proxyFormId = proxyFormId;
			s_pendingThrowRestore.originalFormId = originalFormId;
			s_pendingThrowRestore.actorFormId = 0;
			s_pendingThrowRestore.throwVrControllerIsLeft = vrControllerIsLeft;
			s_pendingThrowRestore.throwIntendedMainHand =
				VRControllerToGameHandIsLeft(vrControllerIsLeft) == (leftHandedMode != 0);
			s_pendingThrowRestore.throwAt = std::chrono::steady_clock::now();
		}

		void PollPendingThrowProxyRestore()
		{
			if (s_pendingThrowRestore.proxyFormId == 0
				|| s_pendingThrowRestore.actorFormId == 0
				|| weaponThrowProxyRemovalDelayMs <= 0)
			{
				return;
			}

			const auto now = std::chrono::steady_clock::now();
			const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(now - s_pendingThrowRestore.throwAt);
			if (elapsed.count() < weaponThrowProxyRemovalDelayMs)
			{
				return;
			}

			// The restore below calls AddItem/RemoveItem/EquipItem. Never do that while a container /
			// barter / gift / inventory menu holds pointers into the player's inventory: keep the
			// pending restore and let it fire on the first poll after the menu closes.
			if (IsInventoryMutatingMenuOpen())
			{
				TraceInventoryTask("PollPendingThrowProxyRestore", true);
				return;
			}
			TraceInventoryTask("PollPendingThrowProxyRestore", false);

			const UInt32 proxyFormId = s_pendingThrowRestore.proxyFormId;
			const UInt32 actorFormId = s_pendingThrowRestore.actorFormId;
			s_pendingThrowRestore = PendingThrowProxyRestore{};

			TESForm* actorForm = LookupFormByID(actorFormId);
			Actor* actor = actorForm ? DYNAMIC_CAST(actorForm, TESForm, Actor) : nullptr;
			if (!actor)
			{
				return;
			}

			LOG_INFO("Weapon Unlocked VR: [throw] proxy removal delay elapsed (%dms) -> restoring inventory for proxy %08X",
				weaponThrowProxyRemovalDelayMs, proxyFormId);

			if (proxyFormId == GetProxyShieldWeaponFormId())
			{
				CompleteShieldProxyStowRestore(actor);
			}
			else if (IsManaged2HProxyForm(proxyFormId))
			{
				Complete2HProxyStowRestore(proxyFormId, actor);
			}
		}

		bool IsHolsterSuppressActive(bool vrControllerIsLeft, UInt32 formId)
		{
			if (!s_holsterSuppress.active)
			{
				return false;
			}
			if (std::chrono::steady_clock::now() > s_holsterSuppress.until)
			{
				s_holsterSuppress.active = false;
				return false;
			}
			if (s_holsterSuppress.vrControllerIsLeft != vrControllerIsLeft)
			{
				return false;
			}
			return formId == 0 || s_holsterSuppress.formId == 0 || s_holsterSuppress.formId == formId;
		}

		bool IsSwapDropDropSuppressActive(UInt32 proxyFormId)
		{
			if (s_swapDropDropSuppress.proxyFormId == 0)
			{
				return false;
			}
			if (std::chrono::steady_clock::now() > s_swapDropDropSuppress.until)
			{
				s_swapDropDropSuppress = SwapDropDropSuppress{};
				return false;
			}
			return proxyFormId == 0 || s_swapDropDropSuppress.proxyFormId == proxyFormId;
		}

		void DoNotifySwapDropTriggerHoldDrop(UInt32 proxyFormId)
		{
			if (proxyFormId == 0)
			{
				return;
			}

			if (s_pendingThrowRestore.proxyFormId == proxyFormId)
			{
				s_pendingThrowRestore = PendingThrowProxyRestore{};
				LOG_INFO("Weapon Unlocked VR: [throw] SDHR trigger-hold drop cancelled false throw pending for proxy %08X",
					proxyFormId);
			}

			s_swapDropDropSuppress.proxyFormId = proxyFormId;
			s_swapDropDropSuppress.until = std::chrono::steady_clock::now()
				+ std::chrono::milliseconds(weaponThrowCorrelateWindowMs > 0 ? weaponThrowCorrelateWindowMs : 500);

			ResetThrowBurst(s_leftHand);
			ResetThrowBurst(s_rightHand);

			LOG_INFO("Weapon Unlocked VR: [throw] SDHR trigger-hold drop owns proxy %08X - throw detect suppressed",
				proxyFormId);
		}

		bool HasQualifiedThrowBurst(bool vrControllerIsLeft, const std::chrono::steady_clock::time_point& now)
		{
			const HandThrowMotion& motion = vrControllerIsLeft ? s_leftHand : s_rightHand;
			if (motion.throwBurstAt == std::chrono::steady_clock::time_point{})
			{
				return false;
			}
			return (now - motion.throwBurstAt) <= std::chrono::milliseconds(weaponThrowCorrelateWindowMs);
		}

		void MarkThrowBurst(HandThrowMotion& motion, const std::chrono::steady_clock::time_point& now)
		{
			motion.throwBurstAt = now;
		}

		void ResetThrowBurst(HandThrowMotion& motion)
		{
			motion.consecutiveFastFrames = 0;
			motion.peakSpeedInBurst = 0.0f;
			motion.prevSpeed = 0.0f;
			motion.throwBurstAt = {};
		}

		void PollOneHandThrowMotion(
			PlayerCharacter* player,
			bool vrControllerIsLeft,
			HandThrowMotion& motion,
			const std::chrono::steady_clock::time_point& now)
		{
			const bool isLeftGameHand = VRControllerToGameHandIsLeft(vrControllerIsLeft);
			TESForm* equipped = player->GetEquippedObject(isLeftGameHand);
			if (!equipped || !IsProxyWeaponOrShieldForm(equipped->formID))
			{
				ResetThrowBurst(motion);
				motion.havePrevSample = false;
				return;
			}

			NiAVObject* trackNode = GetTrackedThrowNode(player, vrControllerIsLeft);
			if (!trackNode)
			{
				motion.havePrevSample = false;
				ResetThrowBurst(motion);
				return;
			}

			const NiPoint3 pos = trackNode->m_worldTransform.pos;
			if (motion.havePrevSample && motion.prevTime != std::chrono::steady_clock::time_point{})
			{
				const float dt = std::chrono::duration<float>(now - motion.prevTime).count();
				if (dt >= (1.0f / 144.0f) && dt <= 0.05f)
				{
					const NiPoint3 velocity = (pos - motion.prevPos) / dt;
					const float speed = magnitude(velocity);
					const float maxSpikeSpeed = weaponThrowMinPeakHandSpeed * 4.0f;
					const float slowSpeed = weaponThrowMinHandSpeed * 0.55f;
					const float resetSpeed = weaponThrowMinHandSpeed * 0.35f;
					const int minFastFrames = weaponThrowMinFastFrames > 0 ? weaponThrowMinFastFrames : 1;

					const bool validSpeed = speed <= maxSpikeSpeed;
					const bool slowToFastSnap = validSpeed
						&& motion.prevSpeed <= slowSpeed
						&& speed >= weaponThrowMinPeakHandSpeed;

					if (validSpeed && speed >= weaponThrowMinHandSpeed)
					{
						++motion.consecutiveFastFrames;
						if (speed > motion.peakSpeedInBurst)
						{
							motion.peakSpeedInBurst = speed;
						}
						if (motion.consecutiveFastFrames >= minFastFrames
							&& motion.peakSpeedInBurst >= weaponThrowMinPeakHandSpeed)
						{
							MarkThrowBurst(motion, now);
						}
					}
					else if (speed < resetSpeed)
					{
						motion.consecutiveFastFrames = 0;
						motion.peakSpeedInBurst = 0.0f;
					}

					if (slowToFastSnap)
					{
						MarkThrowBurst(motion, now);
					}

					motion.prevSpeed = speed;
				}
			}

			motion.prevPos = pos;
			motion.prevTime = now;
			motion.havePrevSample = true;

			if (motion.throwBurstAt != std::chrono::steady_clock::time_point{}
				&& (now - motion.throwBurstAt) > std::chrono::milliseconds(weaponThrowCorrelateWindowMs))
			{
				motion.throwBurstAt = {};
				motion.consecutiveFastFrames = 0;
				motion.peakSpeedInBurst = 0.0f;
			}
		}

		void PollThrowMotion()
		{
			if (!weaponThrowDetectEnable)
			{
				return;
			}

			PlayerCharacter* player = *g_thePlayer;
			if (!player)
			{
				return;
			}

			const auto now = std::chrono::steady_clock::now();
			PollOneHandThrowMotion(player, true, s_leftHand, now);
			PollOneHandThrowMotion(player, false, s_rightHand, now);
			PollPendingThrowProxyRestore();
		}

		void OnThrowDetectPrePhysics(void* /*world*/)
		{
			PollThrowMotion();
		}

		void OnThrowDetectPostPhysics()
		{
			PollThrowMotion();
		}

		class WeaponThrowEquipEventHandler : public BSTEventSink<TESEquipEvent>
		{
		public:
			static WeaponThrowEquipEventHandler* GetSingleton()
			{
				static WeaponThrowEquipEventHandler instance;
				return &instance;
			}

			virtual EventResult ReceiveEvent(TESEquipEvent* evn, EventDispatcher<TESEquipEvent>* /*dispatcher*/) override
			{
				if (!weaponThrowDetectEnable || !evn || evn->equipped)
				{
					return kEvent_Continue;
				}

				PlayerCharacter* player = *g_thePlayer;
				if (!player || !evn->actor)
				{
					return kEvent_Continue;
				}

				Actor* actor = DYNAMIC_CAST(evn->actor, TESObjectREFR, Actor);
				if (!actor || actor != player)
				{
					return kEvent_Continue;
				}

				if (!IsProxyWeaponOrShieldForm(evn->baseObject))
				{
					return kEvent_Continue;
				}

				if (IsModTriggeredProxyUnequip(evn->baseObject))
				{
					return kEvent_Continue;
				}

				// SDHR trigger-hold drop unequips the proxy with a fast hold motion that looks like a
				// throw. If SDHR already claimed this drop (or is about to via a just-fired suppress),
				// do not arm the delayed throw restore path.
				if (IsSwapDropDropSuppressActive(evn->baseObject))
				{
					LOG_INFO("Weapon Unlocked VR: [throw] ignoring proxy unequip %08X - SDHR trigger-hold drop owns it",
						evn->baseObject);
					return kEvent_Continue;
				}

				const std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
				bool vrControllerIsLeft = false;
				bool matched = false;
				for (int i = 0; i < 2; ++i)
				{
					const bool tryLeft = (i == 0);
					if (HasQualifiedThrowBurst(tryLeft, now))
					{
						vrControllerIsLeft = tryLeft;
						matched = true;
						break;
					}
				}

				if (!matched)
				{
					return kEvent_Continue;
				}

				if (IsHolsterSuppressActive(vrControllerIsLeft, evn->baseObject))
				{
					return kEvent_Continue;
				}

				const UInt32 originalFormId = ResolveOriginalFormId(evn->baseObject);
				TESForm* originalForm = LookupFormByID(originalFormId);
				const bool isLeftGameHand = VRControllerToGameHandIsLeft(vrControllerIsLeft);

				NotifyProxyThrowUnequip(evn->baseObject, originalFormId, vrControllerIsLeft);
				LOG_INFO("Weapon Unlocked VR: [throw] weapon throw unequip (%s VR controller, %s game hand): \"%s\" original %08X (proxy %08X) - proxy inventory removal delayed %dms",
					vrControllerIsLeft ? "LEFT" : "RIGHT",
					isLeftGameHand ? "LEFT" : "RIGHT",
					GetFormDisplayName(originalForm),
					originalFormId,
					evn->baseObject,
					weaponThrowProxyRemovalDelayMs);

				HandThrowMotion& motion = vrControllerIsLeft ? s_leftHand : s_rightHand;
				ResetThrowBurst(motion);

				return kEvent_Continue;
			}

		private:
			WeaponThrowEquipEventHandler() = default;
		};

		void DoNotifyShoulderHolsterUnequipSuppress(bool vrControllerIsLeft, UInt32 formId)
		{
			s_holsterSuppress.active = true;
			s_holsterSuppress.vrControllerIsLeft = vrControllerIsLeft;
			s_holsterSuppress.formId = formId;
			s_holsterSuppress.until = std::chrono::steady_clock::now() + std::chrono::milliseconds(weaponThrowCorrelateWindowMs);
		}

		bool DoIsProxyThrowUnequipPending(UInt32 proxyFormId)
		{
			return proxyFormId != 0 && s_pendingThrowRestore.proxyFormId == proxyFormId;
		}

		void DoScheduleDelayedThrowProxyRestore(Actor* actor, UInt32 proxyFormId)
		{
			if (!actor || proxyFormId == 0 || weaponThrowProxyRemovalDelayMs <= 0)
			{
				return;
			}

			s_pendingThrowRestore.actorFormId = actor->formID;
			if (s_pendingThrowRestore.proxyFormId != proxyFormId)
			{
				s_pendingThrowRestore.proxyFormId = proxyFormId;
				s_pendingThrowRestore.throwAt = std::chrono::steady_clock::now();
			}

			LOG_INFO("Weapon Unlocked VR: [throw] deferring proxy stow restore for %08X (%dms)", proxyFormId, weaponThrowProxyRemovalDelayMs);
		}

		void DoCancelProxyThrowUnequipPending(UInt32 proxyFormId)
		{
			if (s_pendingThrowRestore.proxyFormId == proxyFormId)
			{
				s_pendingThrowRestore = PendingThrowProxyRestore{};
				LOG_INFO("Weapon Unlocked VR: [throw] cancelled delayed proxy restore for %08X", proxyFormId);
			}
		}

		bool DoQueryProxyThrowCatchReEquip(
			UInt32 equippedFormId,
			UInt32& outProxyFormId,
			UInt32& outOriginalFormId,
			bool& outVrControllerIsLeft,
			bool& outIntendedMainHand)
		{
			outProxyFormId = 0;
			outOriginalFormId = 0;
			outVrControllerIsLeft = false;
			outIntendedMainHand = false;

			if (equippedFormId == 0 || !IsWithinProxyThrowCatchWindow())
			{
				return false;
			}

			const UInt32 proxyFormId = s_pendingThrowRestore.proxyFormId;
			const UInt32 originalFormId = s_pendingThrowRestore.originalFormId;
			if (proxyFormId == 0 || originalFormId == 0)
			{
				return false;
			}

			if (equippedFormId != proxyFormId && equippedFormId != originalFormId)
			{
				return false;
			}

			if (proxyFormId == GetProxyShieldWeaponFormId())
			{
				if (GetActiveShieldProxyOriginalFormId() != originalFormId)
				{
					return false;
				}
			}
			else if (IsManaged2HProxyForm(proxyFormId))
			{
				if (GetActive2HProxyOriginalFormId(proxyFormId) != originalFormId)
				{
					return false;
				}
			}
			else
			{
				return false;
			}

			outProxyFormId = proxyFormId;
			outOriginalFormId = originalFormId;
			outVrControllerIsLeft = s_pendingThrowRestore.throwVrControllerIsLeft;
			outIntendedMainHand = s_pendingThrowRestore.throwIntendedMainHand;
			return true;
		}

		bool DoIsProxyThrowReEquipRedirectActive(UInt32 proxyFormId)
		{
			return proxyFormId != 0 && s_throwReEquipRedirectProxyFormId == proxyFormId;
		}

		void DoBeginProxyThrowReEquipRedirect(UInt32 proxyFormId)
		{
			s_throwReEquipRedirectProxyFormId = proxyFormId;
		}

		void DoEndProxyThrowReEquipRedirect(UInt32 proxyFormId)
		{
			if (s_throwReEquipRedirectProxyFormId == proxyFormId)
			{
				s_throwReEquipRedirectProxyFormId = 0;
			}
		}
	}

	void NotifyShoulderHolsterUnequipSuppress(bool vrControllerIsLeft, UInt32 formId)
	{
		DoNotifyShoulderHolsterUnequipSuppress(vrControllerIsLeft, formId);
	}

	bool IsProxyThrowUnequipPending(UInt32 proxyFormId)
	{
		return DoIsProxyThrowUnequipPending(proxyFormId);
	}

	void ScheduleDelayedThrowProxyRestore(Actor* actor, UInt32 proxyFormId)
	{
		DoScheduleDelayedThrowProxyRestore(actor, proxyFormId);
	}

	void CancelProxyThrowUnequipPending(UInt32 proxyFormId)
	{
		DoCancelProxyThrowUnequipPending(proxyFormId);
	}

	void NotifySwapDropTriggerHoldDrop(UInt32 proxyFormId)
	{
		DoNotifySwapDropTriggerHoldDrop(proxyFormId);
	}

	bool QueryProxyThrowCatchReEquip(
		UInt32 equippedFormId,
		UInt32& outProxyFormId,
		UInt32& outOriginalFormId,
		bool& outVrControllerIsLeft,
		bool& outIntendedMainHand)
	{
		return DoQueryProxyThrowCatchReEquip(
			equippedFormId,
			outProxyFormId,
			outOriginalFormId,
			outVrControllerIsLeft,
			outIntendedMainHand);
	}

	bool IsProxyThrowReEquipRedirectActive(UInt32 proxyFormId)
	{
		return DoIsProxyThrowReEquipRedirectActive(proxyFormId);
	}

	void BeginProxyThrowReEquipRedirect(UInt32 proxyFormId)
	{
		DoBeginProxyThrowReEquipRedirect(proxyFormId);
	}

	void EndProxyThrowReEquipRedirect(UInt32 proxyFormId)
	{
		DoEndProxyThrowReEquipRedirect(proxyFormId);
	}

	void PollWeaponThrowDetect()
	{
		PollThrowMotion();
	}

	void RegisterWeaponThrowDetectCallbacks()
	{
		if (!weaponThrowDetectEnable)
		{
			return;
		}

		EventDispatcherList* dispatcherList = GetEventDispatcherList();
		if (dispatcherList)
		{
			dispatcherList->unk4D0.AddEventSink(WeaponThrowEquipEventHandler::GetSingleton());
		}

		if (higgsInterface)
		{
			higgsInterface->AddPrePhysicsStepCallback(OnThrowDetectPrePhysics);
			higgsInterface->AddPostVrikPostHiggsCallback(OnThrowDetectPostPhysics);
		}
	}
}
