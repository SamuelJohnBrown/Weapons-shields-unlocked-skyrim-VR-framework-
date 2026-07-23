#pragma once

#include "skse64/PluginAPI.h"

class TESForm;
class Actor;

namespace SwapDropAndHoldReduxAPI
{
	struct ISwapDropAndHoldReduxInterface001;
}

namespace BarebonesVR
{
	void SetupShieldMainHandLog();
	void RegisterShieldMainHandLogCallbacks(PluginHandle pluginHandle, SKSEMessagingInterface* messaging);
	void CleanupProxyWeaponOnLoad();

	// Overrides the game's melee linear-velocity blocking threshold (fMeleeLinearVelocityThreshold_
	// Blocking) so a WEAPON block engages/holds while the weapon is moving - required for the 2H weapon
	// blocking stance to work (mirrors DualWieldBlockVR). Call once after data load.
	void ApplyMeleeBlockingVelocityThreshold();

	// DIAGNOSTIC (remove with the freeze tracer): arms the flush-on-write breadcrumb trace for a
	// bounded window. Called from the 2H equip path so the shared per-frame tick is traced during a
	// 2H equip too. Writes to "Weapon Unlocked VR.freezetrace.log".
	void ArmFreezeTrace(const char* reason);

	// Called by the 2H module when an OFF-hand 2H weapon equip begins while a proxy shield is in the
	// main hand. Cancels the shield stow the displacing 2H weapon would otherwise trigger and re-seats
	// the proxy shield to the main hand so the player keeps shield (main) + 2H weapon (off).
	void NotifyOffHand2HEquipKeepShield();

	// Main-hand 2H equip while a proxy shield is active: stow the shield (restore original, remove proxy).
	void NotifyMainHand2HEquipStowShield(Actor* actor);

	// Called by the 2H module once the OFF-hand 2H proxy is actually equipped in the off hand, so the
	// shield module can re-seat the proxy shield to the main hand without racing the 2H conversion.
	// twoHandModelPath is the off-hand weapon's mesh path, used to tell the 2H mesh apart from the
	// shield mesh when both share the SHIELD bone.
	void NotifyOffHand2HProxyReady(const char* twoHandModelPath);

	// Registers SKSE co-save serialization so the original shield a proxy stands in for persists
	// across hard loads (save -> desktop -> reload), letting us restore it instead of losing it.
	void RegisterShieldSerialization(SKSESerializationInterface* serialization, PluginHandle pluginHandle);

	// Form id of the main-hand proxy weapon that stands in for a shield (Weapon Unlocked VR.esp).
	UInt32 GetProxyShieldWeaponFormId();

	// True for armor with the shield biped slot (real shield, not the proxy weapon).
	bool IsPlayerShieldForm(TESForm* form);

	// Original shield form id while the proxy shield is active (0 if none).
	UInt32 GetActiveShieldProxyOriginalFormId();

	// True when the next shield-proxy unequip event is from our own re-equip flow, not a player throw/stow.
	bool IsInternalShieldProxyUnequipExpected();

	// True while a player stow of the proxy shield is being processed (not a throw).
	bool IsShieldProxyStowPending();

	// Completes a deferred proxy stow restore after a throw removal delay.
	void CompleteShieldProxyStowRestore(Actor* actor);

	// Off-hand real shield + main-hand spell: manual casting is armed from the first block and stays
	// active until the main-hand spell is unequipped (off-hand shield/weapon changes do not disarm).
	bool IsOffHandShieldMainHandManualCastArmed();
	bool OffHandShieldMainHandManualCastEligible(Actor* actor);
	bool IsOffHandRealShieldEquipped(Actor* actor);
	void DisarmOffHandShieldMainHandManualCast();

	// Main-hand proxy shield + off-hand spell: manual casting is armed from the first block and stays
	// active until the proxy shield is unequipped (not when blocking ends).
	bool IsProxyShieldOffHandManualCastArmed();
	bool ProxyShieldOffHandManualCastEligible(Actor* actor);
	void DisarmProxyShieldOffHandManualCast();

	// Registers Swap Drop & Hold Redux callbacks for proxy-shield grab-equip, trigger-hold drop,
	// and cross-body swap into the main hand. Safe to call with nullptr.
	void RegisterSwapDropAndHoldShieldLogging(SwapDropAndHoldReduxAPI::ISwapDropAndHoldReduxInterface001* api);
}
