#pragma once

#include "skse64/PluginAPI.h"
#include "skse64/GameReferences.h"

namespace BarebonesVR
{
	// Per-frame poll (called from the shared HIGGS pre-physics frame loop). When one of our proxy
	// weapons or shields is raised into a shoulder zone, pulling trigger holsters the original
	// item to that shoulder slot (cached and persisted across saves).
	void PollShoulderHolsters();

	// True while a shoulder holster unequip/restore is in flight for the given proxy form.
	bool IsShoulderHolsterPendingForProxy(UInt32 proxyFormId);

	// After a proxy restore adds the original back to inventory, finalize holstering to the shoulder.
	bool ShouldFinalizeAsShoulderHolster(UInt32 restoredFormId, int* outShoulderZone);
	void FinalizeShoulderHolsterRestore(Actor* actor, UInt32 restoredFormId, int shoulderZone);

	// Form id holstered on the given shoulder (shoulderZone 1 = left, 2 = right). 0 if empty.
	UInt32 GetShoulderHolsterCachedFormId(int shoulderZone);

	// SKSE co-save hooks (wired from the shield serialization callbacks).
	void ShoulderHolsterWriteSaveRecord(SKSESerializationInterface* intfc);
	bool ShoulderHolsterHandleLoadRecord(SKSESerializationInterface* intfc, UInt32 type, UInt32 length);
	void ShoulderHolsterResetPersisted();

	// Detects FalseEdgeVR and logs whether custom shoulder holsters are active.
	void SetupShoulderHolster();

	// False when FalseEdgeVR owns holsters or [ShoulderHolster] Enable=0 in INI.
	bool IsShoulderHolsterSystemEnabled();
}
