#include "config.h"

#include <cstdio>

namespace BarebonesVR {
		
	int logging = 0;
    int leftHandedMode = 0;

    float shieldModelRotX = 0.0f;
    float shieldModelRotY = 0.0f;
    float shieldModelRotZ = 0.0f;
    float shieldModelPosX = 0.0f;
    float shieldModelPosY = 0.0f;
    float shieldModelPosZ = 0.0f;
    float shieldModelScale = 1.0f;

    float blockMinForwardDistance = 8.0f;
    float blockMaxVerticalDistance = 30.0f;
    float blockFaceForwardThreshold = 0.5f;
    float blockExitForwardDistance = -10.0f;
    float blockExitVerticalDistance = 40.0f;
    float blockExitFaceThreshold = -0.3f;
    int   blockFaceAxis = 2;
    int   blockFaceAxisSign = -1;
    // Off-hand-weapon (dual-wield) overrides for the block-pose face detection. The engine holds the
    // main-hand proxy ~90 degrees rotated when dual-wielding, so the forward-facing axis differs.
    // -1 axis / 0 sign mean "inherit the single-hand FaceAxis / FaceAxisSign".
    int   blockFaceAxisDualWield = 0;
    int   blockFaceAxisSignDualWield = -1;
    int   blockStanceStabilityFrames = 4;
    int   blockStanceDebug = 0;

    int   twoHandedBladeAxis = 1;
    float twoHandedBlockMinForwardDistance = 22.0f;
    float twoHandedBlockMaxVerticalDistance = 32.0f;
    float twoHandedBlockMinExtensionAlignment = 0.62f;
    float twoHandedBlockMaxLateralDistance = 20.0f;
    float twoHandedBlockTiltMin = 0.45f;
    float twoHandedBlockTiltMax = 0.82f;
    float twoHandedBlockExitForwardDistance = 14.0f;
    float twoHandedBlockExitVerticalDistance = 37.0f;
    float twoHandedBlockExitExtensionAlignment = 0.42f;
    float twoHandedBlockExitMaxLateralDistance = 28.0f;
    float twoHandedBlockExitTiltMin = 0.39f;
    float twoHandedBlockExitTiltMax = 0.85f;
    float blockingVelocityThreshold = 0.4f;

    int proxyDamageHide = 5;
    int proxyDamageFalmer = 6;
    int proxyDamageIron = 7;
    int proxyDamageImperialLight = 7;
    int proxyDamageBandedIron = 8;
    int proxyDamageSteel = 9;
    int proxyDamageImperial = 9;
    int proxyDamageChitin = 10;
    int proxyDamageDwarven = 11;
    int proxyDamageElven = 12;
    int proxyDamageBonemold = 13;
    int proxyDamageOrcish = 14;
    int proxyDamageGlass = 15;
    int proxyDamageEbony = 17;
    int proxyDamageStalhrim = 18;
    int proxyDamageDaedric = 20;
    int proxyDamageDragonscale = 21;
    int proxyDamageDragonplate = 22;

    // Shoulder holster zones. Defaults are derived from VRIK's shoulder slot transforms (left slot 11
    // posX=-13.4 posY=-7.6, right slot 12 posX=14.1 posY=-9.0): side ~= average |X|, forward ~= average
    // Y (behind the head), vertical seeded below the head (calibrate in-headset with Debug=1). Radius is
    // a touch above VRIK's slotActivationDistance (10).
    int   shoulderHolsterEnable = 1;
    float shoulderOffsetSide = 13.8f;
    float shoulderOffsetForward = -8.3f;
    float shoulderOffsetVertical = -12.5f;
    float shoulderRadius = 12.0f;
    int   shoulderHapticIntervalMs = 120;
    int   shoulderHapticDurationUs = 1500;
    int   shoulderZoneDwellMs = 1500;

    int   weaponThrowDetectEnable = 1;
    float weaponThrowMinHandSpeed = 150.0f;
    float weaponThrowMinPeakHandSpeed = 280.0f;
    int   weaponThrowMinFastFrames = 2;
    int   weaponThrowCorrelateWindowMs = 800;
    int   weaponThrowProxyRemovalDelayMs = 4000;

    int diagSkipShieldModelSwap = 0;
    int diagSkip2HModelSwap = 0;
    int disableMoreHud = 1;
    int patchMoreHud = 1;
    int containerTrace = 0;
    int equipTrace = 0;
    int shieldReparentStableFrames = 3;
    int shieldReparentTimeoutMs = 2000;
    int shieldDetachDelayFrames = 3;
    int shieldCollisionReenableFrames = 120;

    static int ParseIntOr(const std::string& s, int fallback)
    {
        try { return std::stoi(s); }
        catch (...) { return fallback; }
    }

    static float ParseFloatOr(const std::string& s, float fallback)
    {
        try { return std::stof(s); }
        catch (...) { return fallback; }
    }

    void loadConfig() 
    {
        std::string runtimeDirectory = GetRuntimeDirectory();

        if (!runtimeDirectory.empty()) 
        {
            std::string filepath = runtimeDirectory + "Data\\SKSE\\Plugins\\Weapon Unlocked VR.ini";
            std::ifstream file(filepath);

            if (!file.is_open()) 
            {
                transform(filepath.begin(), filepath.end(), filepath.begin(), ::tolower);
                file.open(filepath);
            }

            if (file.is_open()) 
            {
                std::string line;
                std::string currentSection;

                while (std::getline(file, line)) 
                {
                    trim(line);
                    skipComments(line);

                    if (line.empty()) continue;

                    if (line[0] == '[') 
                    {
                        // New section
                        size_t endBracket = line.find(']');
                        if (endBracket != std::string::npos) 
                        {
                            currentSection = line.substr(1, endBracket - 1);
                            trim(currentSection);                            
                        }
                    }
                    else if (currentSection == "Settings") 
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "Logging") 
                        {
                            logging = std::stoi(variableValueStr);
                        }
                    }
                    else if (currentSection == "ShieldModel")
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "RotX") { shieldModelRotX = ParseFloatOr(variableValueStr, shieldModelRotX); }
                        else if (variableName == "RotY") { shieldModelRotY = ParseFloatOr(variableValueStr, shieldModelRotY); }
                        else if (variableName == "RotZ") { shieldModelRotZ = ParseFloatOr(variableValueStr, shieldModelRotZ); }
                        else if (variableName == "PosX") { shieldModelPosX = ParseFloatOr(variableValueStr, shieldModelPosX); }
                        else if (variableName == "PosY") { shieldModelPosY = ParseFloatOr(variableValueStr, shieldModelPosY); }
                        else if (variableName == "PosZ") { shieldModelPosZ = ParseFloatOr(variableValueStr, shieldModelPosZ); }
                        else if (variableName == "Scale") { shieldModelScale = ParseFloatOr(variableValueStr, shieldModelScale); }
                    }
                    else if (currentSection == "BlockingStance")
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "MinForwardDistance") { blockMinForwardDistance = ParseFloatOr(variableValueStr, blockMinForwardDistance); }
                        else if (variableName == "MaxVerticalDistance") { blockMaxVerticalDistance = ParseFloatOr(variableValueStr, blockMaxVerticalDistance); }
                        else if (variableName == "FaceForwardThreshold") { blockFaceForwardThreshold = ParseFloatOr(variableValueStr, blockFaceForwardThreshold); }
                        else if (variableName == "ExitForwardDistance") { blockExitForwardDistance = ParseFloatOr(variableValueStr, blockExitForwardDistance); }
                        else if (variableName == "ExitVerticalDistance") { blockExitVerticalDistance = ParseFloatOr(variableValueStr, blockExitVerticalDistance); }
                        else if (variableName == "ExitFaceThreshold") { blockExitFaceThreshold = ParseFloatOr(variableValueStr, blockExitFaceThreshold); }
                        else if (variableName == "FaceAxis") { blockFaceAxis = ParseIntOr(variableValueStr, blockFaceAxis); }
                        else if (variableName == "FaceAxisSign") { blockFaceAxisSign = ParseIntOr(variableValueStr, blockFaceAxisSign); }
                        else if (variableName == "FaceAxisDualWield") { blockFaceAxisDualWield = ParseIntOr(variableValueStr, blockFaceAxisDualWield); }
                        else if (variableName == "FaceAxisSignDualWield") { blockFaceAxisSignDualWield = ParseIntOr(variableValueStr, blockFaceAxisSignDualWield); }
                        else if (variableName == "StabilityFrames") { blockStanceStabilityFrames = ParseIntOr(variableValueStr, blockStanceStabilityFrames); }
                        else if (variableName == "Debug") { blockStanceDebug = ParseIntOr(variableValueStr, blockStanceDebug); }
                    }
                    else if (currentSection == "TwoHandedBlockingStance")
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "BladeAxis") { twoHandedBladeAxis = ParseIntOr(variableValueStr, twoHandedBladeAxis); }
                        else if (variableName == "MinForwardDistance") { twoHandedBlockMinForwardDistance = ParseFloatOr(variableValueStr, twoHandedBlockMinForwardDistance); }
                        else if (variableName == "MaxVerticalDistance") { twoHandedBlockMaxVerticalDistance = ParseFloatOr(variableValueStr, twoHandedBlockMaxVerticalDistance); }
                        else if (variableName == "MinExtensionAlignment") { twoHandedBlockMinExtensionAlignment = ParseFloatOr(variableValueStr, twoHandedBlockMinExtensionAlignment); }
                        else if (variableName == "MaxLateralDistance") { twoHandedBlockMaxLateralDistance = ParseFloatOr(variableValueStr, twoHandedBlockMaxLateralDistance); }
                        else if (variableName == "TiltMin") { twoHandedBlockTiltMin = ParseFloatOr(variableValueStr, twoHandedBlockTiltMin); }
                        else if (variableName == "TiltMax") { twoHandedBlockTiltMax = ParseFloatOr(variableValueStr, twoHandedBlockTiltMax); }
                        else if (variableName == "ExitForwardDistance") { twoHandedBlockExitForwardDistance = ParseFloatOr(variableValueStr, twoHandedBlockExitForwardDistance); }
                        else if (variableName == "ExitVerticalDistance") { twoHandedBlockExitVerticalDistance = ParseFloatOr(variableValueStr, twoHandedBlockExitVerticalDistance); }
                        else if (variableName == "ExitExtensionAlignment") { twoHandedBlockExitExtensionAlignment = ParseFloatOr(variableValueStr, twoHandedBlockExitExtensionAlignment); }
                        else if (variableName == "ExitMaxLateralDistance") { twoHandedBlockExitMaxLateralDistance = ParseFloatOr(variableValueStr, twoHandedBlockExitMaxLateralDistance); }
                        else if (variableName == "ExitTiltMin") { twoHandedBlockExitTiltMin = ParseFloatOr(variableValueStr, twoHandedBlockExitTiltMin); }
                        else if (variableName == "ExitTiltMax") { twoHandedBlockExitTiltMax = ParseFloatOr(variableValueStr, twoHandedBlockExitTiltMax); }
                        else if (variableName == "VelocityThreshold") { blockingVelocityThreshold = ParseFloatOr(variableValueStr, blockingVelocityThreshold); }
                    }
                    else if (currentSection == "ProxyDamage")
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "Hide") { proxyDamageHide = ParseIntOr(variableValueStr, proxyDamageHide); }
                        else if (variableName == "Falmer") { proxyDamageFalmer = ParseIntOr(variableValueStr, proxyDamageFalmer); }
                        else if (variableName == "Iron") { proxyDamageIron = ParseIntOr(variableValueStr, proxyDamageIron); }
                        else if (variableName == "ImperialLight") { proxyDamageImperialLight = ParseIntOr(variableValueStr, proxyDamageImperialLight); }
                        else if (variableName == "BandedIron") { proxyDamageBandedIron = ParseIntOr(variableValueStr, proxyDamageBandedIron); }
                        else if (variableName == "Steel") { proxyDamageSteel = ParseIntOr(variableValueStr, proxyDamageSteel); }
                        else if (variableName == "Imperial") { proxyDamageImperial = ParseIntOr(variableValueStr, proxyDamageImperial); }
                        else if (variableName == "Chitin") { proxyDamageChitin = ParseIntOr(variableValueStr, proxyDamageChitin); }
                        else if (variableName == "Dwarven") { proxyDamageDwarven = ParseIntOr(variableValueStr, proxyDamageDwarven); }
                        else if (variableName == "Elven") { proxyDamageElven = ParseIntOr(variableValueStr, proxyDamageElven); }
                        else if (variableName == "Bonemold") { proxyDamageBonemold = ParseIntOr(variableValueStr, proxyDamageBonemold); }
                        else if (variableName == "Orcish") { proxyDamageOrcish = ParseIntOr(variableValueStr, proxyDamageOrcish); }
                        else if (variableName == "Glass") { proxyDamageGlass = ParseIntOr(variableValueStr, proxyDamageGlass); }
                        else if (variableName == "Ebony") { proxyDamageEbony = ParseIntOr(variableValueStr, proxyDamageEbony); }
                        else if (variableName == "Stalhrim") { proxyDamageStalhrim = ParseIntOr(variableValueStr, proxyDamageStalhrim); }
                        else if (variableName == "Daedric") { proxyDamageDaedric = ParseIntOr(variableValueStr, proxyDamageDaedric); }
                        else if (variableName == "Dragonscale") { proxyDamageDragonscale = ParseIntOr(variableValueStr, proxyDamageDragonscale); }
                        else if (variableName == "Dragonplate") { proxyDamageDragonplate = ParseIntOr(variableValueStr, proxyDamageDragonplate); }
                    }
                    else if (currentSection == "ShoulderHolster")
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "Enable") { shoulderHolsterEnable = ParseIntOr(variableValueStr, shoulderHolsterEnable); }
                        else if (variableName == "OffsetSide") { shoulderOffsetSide = ParseFloatOr(variableValueStr, shoulderOffsetSide); }
                        else if (variableName == "OffsetForward") { shoulderOffsetForward = ParseFloatOr(variableValueStr, shoulderOffsetForward); }
                        else if (variableName == "OffsetVertical") { shoulderOffsetVertical = ParseFloatOr(variableValueStr, shoulderOffsetVertical); }
                        else if (variableName == "Radius") { shoulderRadius = ParseFloatOr(variableValueStr, shoulderRadius); }
                        else if (variableName == "HapticIntervalMs") { shoulderHapticIntervalMs = ParseIntOr(variableValueStr, shoulderHapticIntervalMs); }
                        else if (variableName == "HapticDurationUs") { shoulderHapticDurationUs = ParseIntOr(variableValueStr, shoulderHapticDurationUs); }
                        else if (variableName == "ZoneDwellMs") { shoulderZoneDwellMs = ParseIntOr(variableValueStr, shoulderZoneDwellMs); }
                    }
                    else if (currentSection == "WeaponThrow")
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "Enable") { weaponThrowDetectEnable = ParseIntOr(variableValueStr, weaponThrowDetectEnable); }
                        else if (variableName == "MinHandSpeed") { weaponThrowMinHandSpeed = ParseFloatOr(variableValueStr, weaponThrowMinHandSpeed); }
                        else if (variableName == "MinPeakHandSpeed") { weaponThrowMinPeakHandSpeed = ParseFloatOr(variableValueStr, weaponThrowMinPeakHandSpeed); }
                        else if (variableName == "MinFastFrames") { weaponThrowMinFastFrames = ParseIntOr(variableValueStr, weaponThrowMinFastFrames); }
                        else if (variableName == "CorrelateWindowMs") { weaponThrowCorrelateWindowMs = ParseIntOr(variableValueStr, weaponThrowCorrelateWindowMs); }
                        else if (variableName == "ProxyRemovalDelayMs") { weaponThrowProxyRemovalDelayMs = ParseIntOr(variableValueStr, weaponThrowProxyRemovalDelayMs); }
                    }
                    else if (currentSection == "Diagnostics")
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "SkipShieldModelSwap") { diagSkipShieldModelSwap = ParseIntOr(variableValueStr, diagSkipShieldModelSwap); }
                        else if (variableName == "Skip2HModelSwap") { diagSkip2HModelSwap = ParseIntOr(variableValueStr, diagSkip2HModelSwap); }
                        else if (variableName == "ContainerTrace") { containerTrace = ParseIntOr(variableValueStr, containerTrace); }
                        else if (variableName == "EquipTrace") { equipTrace = ParseIntOr(variableValueStr, equipTrace); }
                    }
                    else if (currentSection == "ShieldReparent")
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "StableFrames") { shieldReparentStableFrames = ParseIntOr(variableValueStr, shieldReparentStableFrames); }
                        else if (variableName == "TimeoutMs") { shieldReparentTimeoutMs = ParseIntOr(variableValueStr, shieldReparentTimeoutMs); }
                        else if (variableName == "DetachDelayFrames") { shieldDetachDelayFrames = ParseIntOr(variableValueStr, shieldDetachDelayFrames); }
                        else if (variableName == "CollisionReenableFrames") { shieldCollisionReenableFrames = ParseIntOr(variableValueStr, shieldCollisionReenableFrames); }
                    }
                    else if (currentSection == "Compatibility")
                    {
                        std::string variableName;
                        std::string variableValueStr = GetConfigSettingsStringValue(line, variableName);

                        if (variableName == "DisableMoreHUD") { disableMoreHud = ParseIntOr(variableValueStr, disableMoreHud); }
                        else if (variableName == "PatchMoreHUD") { patchMoreHud = ParseIntOr(variableValueStr, patchMoreHud); }
                    }
                } 
            }
            return;
        }
        return;
    }

	void Log(const int msgLogLevel, const char* fmt, ...)
	{
		if (msgLogLevel > logging)
		{
			return;
		}

		va_list args;
		char logBuffer[4096];

		// _TRUNCATE: an over-long line is cut off instead of invoking the invalid-parameter handler
		// (vsprintf_s aborts the game on overflow).
		va_start(args, fmt);
		_vsnprintf_s(logBuffer, sizeof(logBuffer), _TRUNCATE, fmt, args);
		va_end(args);

		// Pass the text as an argument, not as the format: a '%' inside a logged name must not be
		// re-interpreted as a format specifier.
		_MESSAGE("%s", logBuffer);

		// ContainerTrace / EquipTrace: flush after every line so the log survives a hard crash. Flushes all CRT
		// output streams, including the IDebugLog file (common lib is linked into this DLL).
		if (containerTrace || equipTrace)
		{
			fflush(nullptr);
		}
	}

}