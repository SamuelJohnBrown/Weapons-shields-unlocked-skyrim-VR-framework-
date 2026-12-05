#include "skse64_common/skse_version.h"
#include <shlobj.h>
#include <intrin.h>
#include <string>
#include <xbyak/xbyak.h>

#include "skse64/PluginAPI.h"	
#include "Engine.h"
#include "config.h"
#include "ShieldMainHandLog.h"
#include "2hWeaponsEitherHand.h"
#include "MoreHudCompatibility.h"
#include "ControllerStateCache.h"
#include "MenuSafety.h"
#include "swapdropandholdreduxinterface001.h"

#include "skse64_common/BranchTrampoline.h"

namespace BarebonesVR
{
	static SKSEMessagingInterface* g_messaging = NULL;
	static PluginHandle					g_pluginHandle = kPluginHandle_Invalid;
	static SKSEPapyrusInterface* g_papyrus = NULL;
	static SKSEObjectInterface* g_object = NULL;
	static SKSESerializationInterface* g_serialization = NULL;
	SKSETaskInterface* g_task = NULL;

	// Defined in 2hWeaponsEitherHand.cpp; used there to detect FalseEdgeVR by reported plugin name.
	extern const PluginInfo* (*g_getPluginInfo)(const char* name);

	static SKSEVRInterface* g_vrInterface = nullptr;

	// Swap Drop & Hold Redux mod-support API (optional dependency; nullptr when not loaded).
	static SwapDropAndHoldReduxAPI::ISwapDropAndHoldReduxInterface001* g_swapDropApi = nullptr;

	#pragma comment(lib, "Ws2_32.lib")

	void SetupReceptors()
	{
		LOG_INFO("Building Event Sinks...");

		
	}

	extern "C" {

		bool SKSEPlugin_Query(const SKSEInterface* skse, PluginInfo* info) {	// Called by SKSE to learn about this plugin and check that it's safe to load it
			gLog.OpenRelative(CSIDL_MYDOCUMENTS, "\\My Games\\Skyrim VR\\SKSE\\Weapon Unlocked VR.log");
			gLog.SetPrintLevel(IDebugLog::kLevel_Error);
			gLog.SetLogLevel(IDebugLog::kLevel_DebugMessage);
			//gLog.SetLogLevel(IDebugLog::kLevel_FatalError);

			std::string logMsg("Weapon Unlocked VR: ");
			logMsg.append(BarebonesVR::MOD_VERSION_STR);
			_MESSAGE(logMsg.c_str());

			// populate info structure
			info->infoVersion = PluginInfo::kInfoVersion;
			info->name = "Weapon Unlocked VR";
			info->version = BarebonesVR::MOD_VERSION;

			// store plugin handle so we can identify ourselves later
			g_pluginHandle = skse->GetPluginHandle();

			std::string skseVers = "SKSE Version: ";
			skseVers += std::to_string(skse->runtimeVersion);
			_MESSAGE(skseVers.c_str());

			if (skse->isEditor)
			{
				_MESSAGE("loaded in editor, marking as incompatible");

				return false;
			}
			else if (skse->runtimeVersion < CURRENT_RELEASE_RUNTIME)
			{
				_MESSAGE("unsupported runtime version %08X", skse->runtimeVersion);

				return false;
			}

			// ### do not do anything else in this callback
			// ### only fill out PluginInfo and return true/false

			// supported runtime version
			return true;
		}

		inline bool file_exists(const std::string& name) {
			struct stat buffer;
			return (stat(name.c_str(), &buffer) == 0);
		}

		static const size_t TRAMPOLINE_SIZE = 256;

		// VRIK restores its per-slot weapon permissions from the SAVE / MCM cache on game load (NOT from
		// vrikslots.ini), which is why editing that file - no matter how early - can never disable the
		// shoulder holsters. Instead we drive VRIK's own published live-setting API (a safe virtual call
		// through its interface vtable) and re-apply after every game load. Setting every weapon-type
		// permission for slots 11 (left shoulder) and 12 (right shoulder) to 0 fully disables both
		// shoulder holsters, per VRIK's own documentation ("set all weapon types to 0 to disable a slot").
		// The before/after read-back is diagnostic: if 'after' lands on 0 (especially from a prior 1) the
		// interface reaches the slot store; if the keys never change we know setSettingDouble doesn't cover
		// slots and must escalate to calling VRIK's VrikSetSlot native directly.
		void ApplyVrikShoulderHolsterDisable()
		{
			if (!vrikInterface)
				return;

			static const char* kShoulderSlotKeys[] = {
				"allowSmallSlot11",  "allowSmallSlot12",
				"allowMediumSlot11", "allowMediumSlot12",
				"allowLargeSlot11",  "allowLargeSlot12",
				"allowRangedSlot11", "allowRangedSlot12",
				"allowShieldSlot11", "allowShieldSlot12",
				"allowTorchSlot11",  "allowTorchSlot12",
			};

			for (const char* key : kShoulderSlotKeys)
			{
				const double before = vrikInterface->getSettingDouble(key);
				vrikInterface->setSettingDouble(key, 0.0);
				const double after = vrikInterface->getSettingDouble(key);
				LOG_INFO("Weapon Unlocked VR: VRIK slot '%s' %.2f -> %.2f (disabling shoulder holster)", key, before, after);
			}
		}

		//Listener for SKSE Messages
		static void TryConnectSwapDropApi()
		{
			if (g_swapDropApi)
			{
				return;
			}

			g_swapDropApi = SwapDropAndHoldReduxAPI::GetSwapDropAndHoldReduxInterface001(g_pluginHandle, g_messaging);
			if (g_swapDropApi)
			{
				_MESSAGE("Got Swap Drop & Hold Redux interface. Buildnumber: %u", g_swapDropApi->GetBuildNumber());
				BarebonesVR::RegisterSwapDropAndHold2HLogging(g_swapDropApi);
				BarebonesVR::RegisterSwapDropAndHoldShieldLogging(g_swapDropApi);
			}
		}

		void OnSKSEMessage(SKSEMessagingInterface::Message* msg)
		{
			if (msg)
			{
				if (msg->type == SKSEMessagingInterface::kMessage_PostLoad)
				{

				}
				else if (msg->type == SKSEMessagingInterface::kMessage_InputLoaded)
				{
					TryConnectSwapDropApi();
					if (!g_swapDropApi)
					{
						_MESSAGE("Swap Drop & Hold Redux not loaded - optional integration disabled.");
					}
					SetupReceptors();
				}
				else if (msg->type == SKSEMessagingInterface::kMessage_DataLoaded)
				{
					BarebonesVR::loadConfig();
					BarebonesVR::RegisterMenuSafety();

					// NEW SKSEVR feature: trampoline interface object from QueryInterface() - Use SKSE existing process code memory pool - allow Skyrim to run without ASLR
					if (BarebonesVR::g_trampolineInterface)
					{
						void* branch = BarebonesVR::g_trampolineInterface->AllocateFromBranchPool(g_pluginHandle, TRAMPOLINE_SIZE);
						if (!branch) {
							_ERROR("couldn't acquire branch trampoline from SKSE. this is fatal. skipping remainder of init process.");
							return;
						}

						g_branchTrampoline.SetBase(TRAMPOLINE_SIZE, branch);

						void* local = BarebonesVR::g_trampolineInterface->AllocateFromLocalPool(g_pluginHandle, TRAMPOLINE_SIZE);
						if (!local) {
							_ERROR("couldn't acquire codegen buffer from SKSE. this is fatal. skipping remainder of init process.");
							return;
						}

						g_localTrampoline.SetBase(TRAMPOLINE_SIZE, local);

						LOG_INFO("Using new SKSEVR trampoline interface memory pool alloc for codegen buffers.");
					}
					else  // otherwise if using an older SKSEVR version, fall back to old code
					{

						if (!g_branchTrampoline.Create(TRAMPOLINE_SIZE))  // don't need such large buffers
						{
							_FATALERROR("[ERROR] couldn't create branch trampoline. this is fatal. skipping remainder of init process.");
							return;
						}

						if (!g_localTrampoline.Create(TRAMPOLINE_SIZE, nullptr))
						{
							_FATALERROR("[ERROR] couldn't create codegen buffer. this is fatal. skipping remainder of init process.");
							return;
						}

						LOG_INFO("Using legacy SKSE trampoline creation.");
					}

					BarebonesVR::HandleMoreHudCompatibilityLate();

					BarebonesVR::GameLoad();
					BarebonesVR::StartMod();

					// Relax the melee blocking velocity gate so 2H weapon blocks engage (DWBVR-style).
					BarebonesVR::ApplyMeleeBlockingVelocityThreshold();
				}
				else if (msg->type == SKSEMessagingInterface::kMessage_PostPostLoad)
				{
					// NOTE: this block runs at PostPostLoad, BEFORE loadConfig() (DataLoaded), so the
					// INI-gated LOG_INFO level is still 0 here and would swallow these lines. Use
					// _MESSAGE so the interface fetch results always reach the log.
					higgsInterface = HiggsPluginAPI::GetHiggsInterface001(g_pluginHandle, g_messaging);
					if (higgsInterface)
					{
						_MESSAGE("Got HIGGS interface. Buildnumber: %d", higgsInterface->GetBuildNumber());
					}
					else
					{
						_MESSAGE("Did not get HIGGS interface");
					}

					vrikInterface = vrikPluginApi::getVrikInterface001(g_pluginHandle, g_messaging);
					if (vrikInterface)
					{
						unsigned int vrikBuildNumber = vrikInterface->getBuildNumber();
						if (vrikBuildNumber < 80400)
						{
							ShowErrorBoxAndTerminate("[CRITICAL] VRIK's older versions are not compatible with Immersive Crossbow Reload VR. Make sure you have VRIK version 0.8.4 or higher, preferably the latest.");
						}
						_MESSAGE("Got VRIK interface. Buildnumber: %d", vrikBuildNumber);

						// We provide our own shoulder holsters when FalseEdgeVR is absent; disable VRIK's
						// slots 11 & 12 live. (Re-applied on every game load below, since VRIK restores
						// slots from the save.) When FalseEdgeVR is loaded it owns holsters - leave VRIK alone.
						if (!BarebonesVR::IsFalseEdgeVRPresent())
						{
							ApplyVrikShoulderHolsterDisable();
						}
						else
						{
							LOG_INFO("Weapon Unlocked VR: FalseEdgeVR present - skipping VRIK shoulder slot disable.");
						}
					}
					else
					{
						_MESSAGE("Did not get VRIK interface");
					}

					skyrimVRESLInterface = SkyrimVRESLPluginAPI::GetSkyrimVRESLInterface001(g_pluginHandle, g_messaging);
					if (skyrimVRESLInterface)
					{
						_MESSAGE("Got SkyrimVRESL interface");
					}
					else
					{
						_MESSAGE("Did not get SkyrimVRESL interface");
					}

					TryConnectSwapDropApi();

					BarebonesVR::RegisterShieldMainHandLogCallbacks(g_pluginHandle, g_messaging);

				}
				else if (msg->type == SKSEMessagingInterface::kMessage_PostLoadGame)
				{
					if ((bool)(msg->data) == true)
					{
						BarebonesVR::PostLoadGame();
						BarebonesVR::CleanupProxyWeaponOnLoad();
						BarebonesVR::CleanupProxyGreatswordOnLoad();

						// VRIK restores its saved slot config during load (runs before us, as it loads
						// earlier), so re-assert the shoulder holsters off after that has happened.
						if (!BarebonesVR::IsFalseEdgeVRPresent())
						{
							ApplyVrikShoulderHolsterDisable();
						}
					}
				}
			}
		}

		bool SKSEPlugin_Load(const SKSEInterface* skse) {	// Called by SKSE to load this plugin

			g_getPluginInfo = skse->GetPluginInfo;

			BarebonesVR::loadConfig();
			BarebonesVR::HandleMoreHudCompatibilityEarly();

			g_task = (SKSETaskInterface*)skse->QueryInterface(kInterface_Task);

			g_papyrus = (SKSEPapyrusInterface*)skse->QueryInterface(kInterface_Papyrus);

			g_messaging = (SKSEMessagingInterface*)skse->QueryInterface(kInterface_Messaging);
			g_messaging->RegisterListener(g_pluginHandle, "SKSE", OnSKSEMessage);

			g_vrInterface = (SKSEVRInterface*)skse->QueryInterface(kInterface_VR);
			if (!g_vrInterface) {
				_MESSAGE("[CRITICAL] Couldn't get SKSE VR interface. You probably have an outdated SKSE version.");
				return false;
			}

			// Cache controller state from SKSEVR's listener instead of polling GetControllerState
			// ourselves (polling re-entered SkyUI-VR's hook and crashed inside Scaleform).
			BarebonesVR::RegisterControllerStateCache(g_vrInterface, g_pluginHandle);

			// Co-save serialization: lets the original shield a proxy stands in for persist across a
			// hard load (save -> desktop -> reload) so it isn't lost when the stray proxy is cleaned up.
			g_serialization = (SKSESerializationInterface*)skse->QueryInterface(kInterface_Serialization);
			BarebonesVR::RegisterShieldSerialization(g_serialization, g_pluginHandle);

			// NOTE: VRIK's shoulder holsters (slots 11 & 12) are disabled live via VRIK's setting API
			// in OnSKSEMessage (PostPostLoad + every PostLoadGame). Editing vrikslots.ini does nothing
			// because VRIK restores its slot config from the save/MCM cache, not the file, on load.

			return true;
		}
	};
}