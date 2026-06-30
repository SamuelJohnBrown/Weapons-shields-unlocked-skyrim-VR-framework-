#include "Engine.h"

#include <skse64/PapyrusActor.cpp>
#include "ShieldMainHandLog.h"
#include "2hWeaponsEitherHand.h"
#include "ShoulderHolster.h"
#include "WeaponThrowDetect.h"

namespace BarebonesVR
{
	SKSETrampolineInterface* g_trampolineInterface = nullptr;

	HiggsPluginAPI::IHiggsInterface001* higgsInterface;
	vrikPluginApi::IVrikInterface001* vrikInterface;

	SkyrimVRESLPluginAPI::ISkyrimVRESLInterface001* skyrimVRESLInterface;

	void StartMod()
	{
		SetupShoulderHolster();
		SetupShieldMainHandLog();
		SetupGreatswordEitherHandLog();
		RegisterWeaponThrowDetectCallbacks();
	}
}
