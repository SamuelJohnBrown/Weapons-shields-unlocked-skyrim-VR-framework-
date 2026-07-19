#pragma once

#include "skse64/GameReferences.h"

class TESForm;

namespace BarebonesVR
{
	// Resolves whether an equip that just fired was meant for the main hand or the off hand, using
	// the shared spellwheel-orb / HIGGS-grab / menu-controller wiring (respecting left-handed mode).
	// This is the same detection the shield logic uses, exposed so other equip handlers (e.g. 2H
	// greatswords) can reuse it.
	//
	// Returns true if an intent could be determined; outIntendedMainHand and outFromMenu are then
	// valid. Consumes (clears) any fresh spellwheel or shoulder-holster draw intent, so call it once
	// per equip event. Pass equippedFormId when available so shoulder draw intent matches the item.
	bool ResolveEquipHandIntent(bool& outIntendedMainHand, bool& outFromMenu);
	bool ResolveEquipHandIntentForForm(UInt32 equippedFormId, bool& outIntendedMainHand, bool& outFromMenu);

	// Shoulder holster draw: record which VR controller pulled trigger before EquipItem so the
	// next equip event uses the same main/off-hand resolution as spellwheel orb intent.
	void SetShoulderHolsterDrawEquipIntent(bool isLeftVRController, UInt32 formId);

	// Maps a VR controller to main/off game hand, respecting left-handed mode. Same mapping the
	// spellwheel / holster / menu intent resolution uses.
	bool VRControllerIsOffHand(bool isLeftVRController);

	// Equips the original item using the spellwheel/holster intent pipeline (proxy convert handlers).
	void EquipOriginalItemViaIntentPipeline(Actor* actor, TESForm* originalForm, bool intendedMainHand, bool vrControllerIsLeft);

	// Within ProxyRemovalDelayMs after a throw: if proxy or original is equipped, redirect through
	// the full convert pipeline on the throw hand. Returns true if a redirect was scheduled.
	bool TryHandleThrowCatchReEquip(Actor* actor, UInt32 equippedFormId);

	// For original-item equips within the throw-catch window: arm throw-hand intent and cancel stow.
	bool ArmThrowCatchEquipIntentIfActive(UInt32 equippedFormId);
}
