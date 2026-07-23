#pragma once

#include "skse64/PluginAPI.h"
#include "skse64/GameReferences.h"

namespace BarebonesVR
{
	void PollWeaponThrowDetect();
	void RegisterWeaponThrowDetectCallbacks();

	void NotifyShoulderHolsterUnequipSuppress(bool vrControllerIsLeft, UInt32 formId);

	// True while a throw unequip is waiting out ProxyRemovalDelayMs before inventory restore/removal.
	bool IsProxyThrowUnequipPending(UInt32 proxyFormId);

	// Defers proxy stow restore until the throw removal delay elapses.
	void ScheduleDelayedThrowProxyRestore(Actor* actor, UInt32 proxyFormId);

	// Clears a pending throw restore (e.g. proxy was re-equipped before the delay expired).
	void CancelProxyThrowUnequipPending(UInt32 proxyFormId);

	// SDHR trigger-hold drop owns this unequip: cancel any false throw classification for the proxy
	// and suppress throw detection briefly so delayed restore / catch re-equip cannot race the drop.
	void NotifySwapDropTriggerHoldDrop(UInt32 proxyFormId);

	// True when equippedFormId is the proxy or original from a throw still inside ProxyRemovalDelayMs.
	bool QueryProxyThrowCatchReEquip(
		UInt32 equippedFormId,
		UInt32& outProxyFormId,
		UInt32& outOriginalFormId,
		bool& outVrControllerIsLeft,
		bool& outIntendedMainHand);

	// True while a throw-catch redirect is unequipping the proxy before re-running the convert pipeline.
	bool IsProxyThrowReEquipRedirectActive(UInt32 proxyFormId);

	void BeginProxyThrowReEquipRedirect(UInt32 proxyFormId);
	void EndProxyThrowReEquipRedirect(UInt32 proxyFormId);
}
