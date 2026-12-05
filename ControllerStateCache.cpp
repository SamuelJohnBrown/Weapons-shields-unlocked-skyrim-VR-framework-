#include "ControllerStateCache.h"

#include "config.h"

#include <Windows.h>
#include <atomic>
#include <cstring>

namespace BarebonesVR
{
	namespace
	{
		constexpr uint32_t kMaxDevices = vr_1_0_12::k_unMaxTrackedDeviceCount;

		// Only the first few cache updates per session are traced ([Diagnostics] ContainerTrace = 1):
		// enough to prove the listener is live without flooding the log at 90 Hz.
		constexpr int kTraceFirstUpdates = 12;

		struct CachedControllerState
		{
			vr_1_0_12::VRControllerState_t state;
			ULONGLONG tick;
			bool valid;
		};

		SRWLOCK s_cacheLock = SRWLOCK_INIT;
		CachedControllerState s_cache[kMaxDevices] = {};
		std::atomic<bool> s_registered{ false };
		std::atomic<int> s_traceCount{ 0 };

		// SKSEVR controller-state listener. Runs on whatever thread the game calls GetControllerState
		// from. Copies the state and returns; it must not call back into OpenVR or the game, and it
		// never modifies the state or the block flag, so other listeners (SkyUI-VR, HIGGS) see exactly
		// what they saw before.
		//
		// BUILD CHECK: this must match SKSEVRInterface::ControllerStateCallback in your SKSEVR
		// skse64/PluginAPI.h. See the PR description for exactly what to compare.
		void OnControllerState(uint32_t unControllerDeviceIndex, vr_1_0_12::VRControllerState001_t* pControllerState, uint32_t unControllerStateSize, bool& /*state*/)
		{
			if (!pControllerState || unControllerDeviceIndex >= kMaxDevices)
			{
				return;
			}

			const size_t copySize = unControllerStateSize < sizeof(vr_1_0_12::VRControllerState_t)
				? static_cast<size_t>(unControllerStateSize)
				: sizeof(vr_1_0_12::VRControllerState_t);
			const ULONGLONG now = GetTickCount64();

			AcquireSRWLockExclusive(&s_cacheLock);
			CachedControllerState& slot = s_cache[unControllerDeviceIndex];
			std::memset(&slot.state, 0, sizeof(slot.state));
			std::memcpy(&slot.state, pControllerState, copySize);
			slot.tick = now;
			slot.valid = true;
			const uint64_t pressed = slot.state.ulButtonPressed;
			const float triggerAxis = slot.state.rAxis[1].x;
			ReleaseSRWLockExclusive(&s_cacheLock);

			if (containerTrace)
			{
				const int n = s_traceCount.fetch_add(1, std::memory_order_relaxed);
				if (n < kTraceFirstUpdates)
				{
					LOG_TRACE("Weapon Unlocked VR: [ctl] cache update #%d device=%u size=%u buttons=%016llX trigger=%.2f thread=%lu",
						n + 1, unControllerDeviceIndex, unControllerStateSize,
						static_cast<unsigned long long>(pressed), triggerAxis, GetCurrentThreadId());
				}
			}
		}
	}

	bool RegisterControllerStateCache(SKSEVRInterface* vrInterface, PluginHandle pluginHandle)
	{
		if (s_registered.load())
		{
			return true;
		}
		if (!vrInterface)
		{
			_MESSAGE("Weapon Unlocked VR: [ctl] no SKSEVR interface - controller-state cache NOT registered (controller reads will report 'unknown').");
			return false;
		}

		// Sort order 0: we only observe, so our position relative to other listeners does not matter.
		vrInterface->RegisterForControllerState(pluginHandle, 0, OnControllerState);
		s_registered.store(true);
		_MESSAGE("Weapon Unlocked VR: [ctl] controller-state cache registered with SKSEVR (no direct GetControllerState polling).");
		return true;
	}

	bool GetCachedControllerState(bool isLeftVRController, vr_1_0_12::VRControllerState_t& outState)
	{
		std::memset(&outState, 0, sizeof(outState));
		if (!s_registered.load())
		{
			return false;
		}

		BSOpenVR* openVR = *g_openVR;
		if (!openVR || !openVR->vrSystem)
		{
			return false;
		}

		// GetTrackedDeviceIndexForControllerRole is not routed through the controller-state hook
		// chain, so it is safe to call here.
		vr_1_0_12::ETrackedControllerRole role = isLeftVRController
			? vr_1_0_12::ETrackedControllerRole::TrackedControllerRole_LeftHand
			: vr_1_0_12::ETrackedControllerRole::TrackedControllerRole_RightHand;
		vr_1_0_12::TrackedDeviceIndex_t device = openVR->vrSystem->GetTrackedDeviceIndexForControllerRole(role);
		if (device >= kMaxDevices)  // also rejects k_unTrackedDeviceIndexInvalid
		{
			return false;
		}

		const ULONGLONG now = GetTickCount64();
		bool fresh = false;

		AcquireSRWLockShared(&s_cacheLock);
		const CachedControllerState& slot = s_cache[device];
		if (slot.valid && now - slot.tick <= kControllerStateMaxAgeMs)
		{
			outState = slot.state;
			fresh = true;
		}
		ReleaseSRWLockShared(&s_cacheLock);

		return fresh;
	}
}
