#pragma once

#include "skse64/PluginAPI.h"

class Actor;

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
	// off-hand spellcasting (charge/fire/concentration + magicka) while a 2H proxy is in the main hand,
	// which the engine otherwise treats as two-handed and blocks off-hand casting for.
	void Tick2HManualOffhandCasting();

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
}
