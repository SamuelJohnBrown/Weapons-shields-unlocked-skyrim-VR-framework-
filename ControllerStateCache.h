#pragma once

#include "skse64/PluginAPI.h"
#include "skse64/GameVR.h"

namespace BarebonesVR
{
	// Why this exists (crash log, Sep 2026): we used to poll IVRSystem::GetControllerState ourselves
	// from the HIGGS pre-physics callback. That call is hooked (SKSEVR / skyrimvrtools), and the hook
	// chain runs SkyUI-VR's ControllerStateHook, which Invokes "handleVRButtonUpdate" on a Scaleform
	// movie. Re-entering it from our callback crashed with a null deref inside Scaleform:
	//   higgs_vr -> Weapon Unlocked VR (2hWeaponsEitherHand.cpp:2534 GetControllerState)
	//     -> skyrimvrtools -> SkyUI-VR ControllerStateCB -> GFx Invoke -> SkyrimVR.exe+105AE43
	//
	// Instead we register a controller-state listener with SKSEVR and cache whatever state the GAME
	// itself reads each frame. Our code only ever reads the cache, so it can no longer re-enter
	// SkyUI-VR (from any thread, with or without a menu open).

	// Registers the listener. Call once from SKSEPlugin_Load after the SKSEVR interface is obtained.
	// Returns false (and logs) if the interface is missing.
	bool RegisterControllerStateCache(SKSEVRInterface* vrInterface, PluginHandle pluginHandle);

	// Copies the most recent cached controller state for the left/right VR controller into outState.
	// Never calls IVRSystem::GetControllerState. Returns false (outState zeroed) if there is no fresh
	// state: listener not registered, controller not tracked, or the cached state is older than
	// kControllerStateMaxAgeMs (e.g. the game stopped polling during a load screen).
	bool GetCachedControllerState(bool isLeftVRController, vr_1_0_12::VRControllerState_t& outState);

	constexpr unsigned long long kControllerStateMaxAgeMs = 500;
}
