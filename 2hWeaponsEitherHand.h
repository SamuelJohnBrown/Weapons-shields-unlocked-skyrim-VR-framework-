#pragma once

#include "skse64/PluginAPI.h"

class Actor;

namespace SwapDropAndHoldReduxAPI
{
	struct ISwapDropAndHoldReduxInterface001;
}

namespace BarebonesVR
{
	// Registers a single equip listener that drives the either-hand proxy pipeline for every 2H weapon
	// type (greatswords and warhammers today), determining which hand initiated each equip via the
	// shared spellwheel-orb / HIGGS / menu-controller hand detection (which respects left-handed mode).
	// (Name kept for back-compat with existing wiring.)
	void SetupGreatswordEitherHandLog();

	// Removes any stray 2H-weapon proxies left in inventory after a hard load, restoring each persisted
	// original weapon first (mirrors the shield load-cleanup).
	void CleanupProxyGreatswordOnLoad();

	// True if the given form id is one of the managed 2H-weapon proxy records (greatsword/warhammer/
	// battleaxe). Used by the shield logic so it never caches or re-equips a 2H proxy as an off-hand
	// companion weapon.
	bool IsManaged2HProxyForm(UInt32 formID);

	// Original weapon form id while the given 2H proxy is active (0 if none / unknown proxy).
	UInt32 GetActive2HProxyOriginalFormId(UInt32 proxyFormId);

	// Per-frame poll: logs once (edge-detected) whenever a 2H proxy (greatsword/warhammer/battleaxe) is
	// held in the main hand while a spell is readied in the off hand. Spell equips don't fire
	// TESEquipEvent, so this is polled from the shared HIGGS pre-physics frame loop.
	void Poll2HWeaponMainHandWithOffHandSpell();

	// Per-frame entry point (called from the shared HIGGS pre-physics frame loop): drives manual
	// hand spellcasting when the engine blocks vanilla casting (2H proxy in main hand, proxy shield
	// off-hand spell after the first block, or off-hand real shield with main-hand spell after block).
	void Tick2HManualOffhandCasting();

	// Stops any in-progress manual main-hand cast for the off-hand-shield combo (vanilla restored).
	void StopOffHandShieldMainHandManualCast();

	// Stops any in-progress manual off-hand cast for the proxy-shield combo (vanilla restored).
	void StopProxyShieldOffHandManualCast();

	// Co-save serialization hooks for the 2H-weapon proxies' original-weapon persistence (one record
	// per weapon type). Driven by the unified plugin serialization callbacks in ShieldMainHandLog so a
	// single SKSE save/load/revert callback set handles shields and all 2H weapons.
	void GreatswordWriteSaveRecord(SKSESerializationInterface* intfc);
	bool GreatswordHandleLoadRecord(SKSESerializationInterface* intfc, UInt32 type, UInt32 length);
	void GreatswordResetPersisted();

	// True when FalseEdgeVR.dll is in the load order. Our 2H proxies and custom shoulder holsters defer to it.
	bool IsFalseEdgeVRPresent();

	// True when the next unequip for this 2H proxy is from our own conversion flow, not a player throw/stow.
	bool IsInternal2HProxyUnequipExpected(UInt32 proxyFormId);

	// True while a player stow of the given 2H proxy is being processed (not a throw).
	bool Is2HProxyStowPending(UInt32 proxyFormId);

	// Completes a deferred proxy stow restore after a throw removal delay.
	void Complete2HProxyStowRestore(UInt32 proxyFormId, Actor* actor);

	// Clears a deferred stow flag during throw-catch re-equip redirect.
	void Cancel2HProxyPendingStow(UInt32 proxyFormId);

	// Un-hides a 2H weapon soft-hidden during proxy conversion (countDelta 0 -> 1). Used by throw-catch
	// and other re-equip paths that must not AddItem over an existing hidden entry.
	bool RestoreSoftHidden2HWeapon(Actor* actor, UInt32 weaponFormId);

	// Registers a Swap Drop & Hold Redux catch-all callback that logs grab-equips and cross-body
	// swaps involving a 2H weapon (greatsword/warhammer/battleaxe) or one of our 2H proxies.
	// Safe to call with nullptr (no-op when the provider isn't loaded).
	void RegisterSwapDropAndHold2HLogging(SwapDropAndHoldReduxAPI::ISwapDropAndHoldReduxInterface001* api);

	// Keeps the player weapon drawn during Swap Drop & Hold Redux 2H grab-equip proxy conversion.
	// Called from the shared HIGGS post-VRIK frame loop (2H weapons only).
	void TickGrabEquip2HDrawMaintenance();
}
