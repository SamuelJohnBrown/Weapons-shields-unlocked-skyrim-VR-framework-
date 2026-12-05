#pragma once
#include <iostream>
#include <string>
#include <fstream>
#include <unordered_set>
#include <unordered_map>
#include <vector>
#include <skse64/NiProperties.h>
#include <skse64/NiNodes.h>

#include "skse64\GameSettings.h"
#include "Utility.hpp"

#include <skse64/GameData.h>

#include "higgsinterface001.h"
#include "vrikinterface001.h"
#include "SkyrimVRESLAPI.h"

namespace BarebonesVR {

	// major << 16 | minor << 8 | patch
	const UInt32 MOD_VERSION = 0x010201;
	const std::string MOD_VERSION_STR = "1.2.1";
	extern int leftHandedMode;

	extern int logging;

	// Corrective transform applied to the shield mesh once it is mounted on the proxy weapon.
	// Armor shield meshes are authored for the shield bone, so as a held weapon they need a
	// rotation/offset to sit correctly in the hand. Tunable live via Weapon Unlocked VR.ini
	// (section [ShieldModel]) so the orientation can be dialed in without rebuilding.
	extern float shieldModelRotX;   // degrees
	extern float shieldModelRotY;   // degrees
	extern float shieldModelRotZ;   // degrees
	extern float shieldModelPosX;
	extern float shieldModelPosY;
	extern float shieldModelPosZ;
	extern float shieldModelScale;

	// Detection of the "blocking stance": the proxy weapon-shield held out in front of the player
	// with its face pointing forward. Uses hysteresis - strict thresholds to ENTER the stance,
	// loose ones to LEAVE it - so small wobbles while holding steady don't toggle it.
	// Tunable live via Weapon Unlocked VR.ini ([BlockingStance]).
	extern float blockMinForwardDistance;   // ENTER: how far in front of the head (game units) the shield must be
	extern float blockMaxVerticalDistance;  // ENTER: max |height| difference between head and shield
	extern float blockFaceForwardThreshold; // ENTER: dot(shield face, look forward) must exceed this (1.0 = dead-on)
	extern float blockExitForwardDistance;  // LEAVE: only drops once the shield is pulled back closer than this
	extern float blockExitVerticalDistance; // LEAVE: only drops once the shield falls farther below the head than this (dropped to hip)
	extern float blockExitFaceThreshold;    // LEAVE: only drops once facing falls below this (drastically off-forward)
	extern int   blockFaceAxis;             // which local axis of the weapon node is the shield face: 0=X,1=Y,2=Z
	extern int   blockFaceAxisSign;         // +1 or -1 to flip the face direction
	extern int   blockFaceAxisDualWield;    // off-hand-weapon override for FaceAxis (0=X,1=Y,2=Z); -1 = inherit FaceAxis
	extern int   blockFaceAxisSignDualWield;// off-hand-weapon override for FaceAxisSign (+1/-1); 0 = inherit FaceAxisSign
	extern int   blockStanceStabilityFrames;// frames the new state must persist before toggling (debounce)
	extern int   blockStanceDebug;          // 1 = log computed values each check (for calibration)

	// Detection of the 2H-weapon "blocking stance": one of our 2H proxy weapons (greatsword/warhammer/
	// battleaxe) held out in front of the player at a diagonal (semi horizontal/vertical, like one
	// stroke of an X). Same hysteresis idea as the shield stance. Tunable via [TwoHandedBlockingStance].
	extern int   twoHandedBladeAxis;            // which local axis of the weapon node runs along the blade: 0=X,1=Y,2=Z
	extern float twoHandedBlockMinForwardDistance; // ENTER: how far in front of the head (units) the weapon must be
	extern float twoHandedBlockMaxVerticalDistance;// ENTER: max |height| difference between head and weapon
	extern float twoHandedBlockMinExtensionAlignment; // ENTER: min forward/horizontal ratio (1=straight out, 0=at side)
	extern float twoHandedBlockMaxLateralDistance;    // ENTER: max sideways offset from head (game units)
	extern float twoHandedBlockTiltMin;         // ENTER: min |blade vertical| (0=flat horizontal,1=straight up/down)
	extern float twoHandedBlockTiltMax;         // ENTER: max |blade vertical| - between min/max = diagonal
	extern float twoHandedBlockExitForwardDistance; // LEAVE: drops once pulled back closer than this
	extern float twoHandedBlockExitVerticalDistance;// LEAVE: drops once dropped farther below the head than this
	extern float twoHandedBlockExitExtensionAlignment; // LEAVE: drops once weapon no longer points out front
	extern float twoHandedBlockExitMaxLateralDistance; // LEAVE: drops once weapon drifts too far sideways
	extern float twoHandedBlockExitTiltMin;     // LEAVE: drops once blade tilt falls below this
	extern float twoHandedBlockExitTiltMax;     // LEAVE: drops once blade tilt rises above this
	extern float blockingVelocityThreshold;     // fMeleeLinearVelocityThreshold_Blocking override (<0 = leave game default)

	// Damage record applied to the proxy weapon shield, per shield material tier. The proxy is a
	// weapon so its bash/attack damage is set from these values based on the unequipped shield's
	// material keyword. Tunable live via Weapon Unlocked VR.ini ([ProxyDamage]).
	extern int proxyDamageHide;
	extern int proxyDamageFalmer;
	extern int proxyDamageIron;
	extern int proxyDamageImperialLight;
	extern int proxyDamageBandedIron;
	extern int proxyDamageSteel;
	extern int proxyDamageImperial;
	extern int proxyDamageChitin;
	extern int proxyDamageDwarven;
	extern int proxyDamageElven;
	extern int proxyDamageBonemold;
	extern int proxyDamageOrcish;
	extern int proxyDamageGlass;
	extern int proxyDamageEbony;
	extern int proxyDamageStalhrim;
	extern int proxyDamageDaedric;
	extern int proxyDamageDragonscale;
	extern int proxyDamageDragonplate;

	// Our own shoulder "holster" zones (we disable VRIK's slots 11 & 12 and provide these instead).
	// When a proxy weapon or shield is equipped in either hand and raised into a shoulder zone, logs
	// "weapon ready to holster" and plays haptic feedback. The zone is a sphere anchored to the HMD in
	// a body-yaw frame: OffsetSide is the left/right distance to each shoulder, OffsetForward is
	// forward(+)/back(-) from the head, OffsetVertical is up(+)/down(-) from the head, all in game
	// units; Radius is the activation sphere radius. Tunable via [ShoulderHolster].
	extern int   shoulderHolsterEnable;       // 1 = run shoulder-zone detection
	extern float shoulderOffsetSide;          // lateral distance from head to each shoulder
	extern float shoulderOffsetForward;       // forward(+)/back(-) offset of the shoulder from the head
	extern float shoulderOffsetVertical;      // up(+)/down(-) offset of the shoulder from the head
	extern float shoulderRadius;              // activation sphere radius around each shoulder
	extern int   shoulderHapticIntervalMs;    // ms between haptic ticks while the hand is in a zone
	extern int   shoulderHapticDurationUs;    // haptic pulse duration in microseconds
	extern int   shoulderZoneDwellMs;         // ms hand must stay in zone before holster/draw is allowed

	// Weapon throw unequip detection for proxy weapons/shields. Tunable via [WeaponThrow].
	extern int   weaponThrowDetectEnable;
	extern float weaponThrowMinHandSpeed;       // per-frame speed during a throw burst (u/s)
	extern float weaponThrowMinPeakHandSpeed;   // peak speed required in a burst (u/s)
	extern int   weaponThrowMinFastFrames;      // consecutive fast frames required
	extern int   weaponThrowCorrelateWindowMs;  // ms after burst ends to match proxy unequip
	extern int   weaponThrowProxyRemovalDelayMs; // ms to keep proxy in inventory after throw unequip

	// Diagnostics (freeze investigation). When set to 1, the proxy is equipped WITHOUT swapping
	// in the real shield / original weapon mesh - the proxy keeps its native mesh. This is used to
	// confirm whether bringing the shield-NIF-as-a-weapon (its async load/attach/skin/render) is the
	// trigger for the post-equip freeze. Tunable live via Weapon Unlocked VR.ini ([Diagnostics]).
	extern int diagSkipShieldModelSwap;  // 1 = do not apply the shield mesh to the main-hand proxy
	extern int diagSkip2HModelSwap;      // 1 = do not apply the original 2H weapon mesh to the proxy

	// When 1 (default), disable moreHUD while our 2H proxy system is active (FalseEdgeVR absent).
	extern int disableMoreHud;
	// When 1 (default), apply the moreHUD runtime null-guard byte patch if moreHUD is already loaded
	// (only when DisableMoreHUD = 1 and FalseEdgeVR is absent). [Compatibility] PatchMoreHUD.
	extern int patchMoreHud;

	// [Diagnostics] ContainerTrace: 1 = log [menu] open/close, [inv] inventory task runs/deferrals
	// with menuOpen, and the first [ctl] controller-cache updates; flushes the log after every line.
	extern int containerTrace;

	// [Diagnostics] EquipTrace: 1 = log every step of the shield -> main-hand equip chain ([equip]
	// lines with frame number, thread id and node pointers); flushes the log after every line.
	extern int equipTrace;

	// [ShieldReparent] timing for moving the proxy shield mesh from the SHIELD bone to the WEAPON bone.
	extern int shieldReparentStableFrames;   // frames the new mesh must sit unchanged on SHIELD before we move it
	extern int shieldReparentTimeoutMs;      // give up (cleanly) if the mesh never settles within this
	extern int shieldDetachDelayFrames;      // frames to wait after a proxy unequip before detaching our moved mesh
	extern int shieldCollisionReenableFrames;// frames after the reparent before HIGGS weapon collision comes back

	void loadConfig();
	
	void Log(const int msgLogLevel, const char* fmt, ...);
	enum eLogLevels
	{
		LOGLEVEL_ERR = 0,
		LOGLEVEL_WARN,
		LOGLEVEL_INFO,
	};


#define LOG(fmt, ...) Log(LOGLEVEL_WARN, fmt, ##__VA_ARGS__)
#define LOG_ERR(fmt, ...) Log(LOGLEVEL_ERR, fmt, ##__VA_ARGS__)
#define LOG_INFO(fmt, ...) Log(LOGLEVEL_INFO, fmt, ##__VA_ARGS__)
// ContainerTrace lines: written whenever [Diagnostics] ContainerTrace = 1, regardless of Logging.
#define LOG_TRACE(fmt, ...) do { if (containerTrace) Log(LOGLEVEL_ERR, fmt, ##__VA_ARGS__); } while (0)


}