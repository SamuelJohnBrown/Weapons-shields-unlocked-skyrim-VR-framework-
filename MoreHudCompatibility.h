#pragma once

namespace BarebonesVR
{
	// When our 2H proxy system is active, moreHUD's inventory/crosshair lookups CTD on proxy equips.
	// Try to rename AHZmoreHUDPlugin.dll before SKSE loads it (! load-order prefix on our DLL helps).
	// If moreHUD is already loaded this session, apply a small runtime guard patch instead.
	void HandleMoreHudCompatibilityEarly();

	// Backup patch after DataLoaded (moreHUD installs its hooks in kMessage_DataLoaded).
	void HandleMoreHudCompatibilityLate();
}
