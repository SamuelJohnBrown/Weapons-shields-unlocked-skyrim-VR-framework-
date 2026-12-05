#include "MoreHudCompatibility.h"

#include "2hWeaponsEitherHand.h"
#include "config.h"

#include "skse64_common/skse_version.h"

#include <Windows.h>
#include <cstring>
#include <string>

namespace BarebonesVR
{
	namespace
	{
		const char* kMoreHudDllName = "AHZmoreHUDPlugin.dll";
		const char* kMoreHudDisabledSuffix = ".disabled_by_weapon_unlocked_vr";

		// AHZmoreHUDPlugin.dll v1.1 VR (Skyrim VR 1.4.15): null inventory snapshot CTD at this RVA.
		const uintptr_t kMoreHudInventoryNullGuardRva = 0x3640B;
		const uint8_t kMoreHudInventoryNullGuardExpected[] = { 0x48, 0x83, 0x7B, 0x08, 0x00 };
		const uint8_t kMoreHudInventoryNullGuardPatched[] = { 0x48, 0x85, 0xDB, 0x74, 0x02 };

		bool ShouldManageMoreHud()
		{
			return disableMoreHud != 0 && !IsFalseEdgeVRPresent();
		}

		bool GetSksePluginsDirectory(std::string& outDir)
		{
			HMODULE self = nullptr;
			if (!GetModuleHandleExA(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				reinterpret_cast<LPCSTR>(&GetSksePluginsDirectory),
				&self) || !self)
			{
				return false;
			}

			char modulePath[MAX_PATH] = {};
			if (!GetModuleFileNameA(self, modulePath, MAX_PATH))
			{
				return false;
			}

			outDir.assign(modulePath);
			const size_t slash = outDir.find_last_of("\\/");
			if (slash == std::string::npos)
			{
				return false;
			}
			outDir.resize(slash + 1);
			return true;
		}

		std::string BuildPluginPath(const std::string& pluginsDir, const char* fileName)
		{
			return pluginsDir + fileName;
		}

		bool FileExistsA(const std::string& path)
		{
			const DWORD attrs = GetFileAttributesA(path.c_str());
			return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
		}

		void TryRestoreMoreHudOnDisk(const std::string& pluginsDir)
		{
			const std::string disabledPath = BuildPluginPath(pluginsDir, kMoreHudDllName) + kMoreHudDisabledSuffix;
			const std::string activePath = BuildPluginPath(pluginsDir, kMoreHudDllName);
			if (!FileExistsA(disabledPath) || FileExistsA(activePath))
			{
				return;
			}

			if (MoveFileA(disabledPath.c_str(), activePath.c_str()))
			{
				_MESSAGE("Weapon Unlocked VR: restored %s (FalseEdgeVR owns 2H weapons - moreHUD re-enabled).", kMoreHudDllName);
			}
		}

		void TryDisableMoreHudOnDisk(const std::string& pluginsDir)
		{
			const std::string activePath = BuildPluginPath(pluginsDir, kMoreHudDllName);
			const std::string disabledPath = activePath + kMoreHudDisabledSuffix;
			if (!FileExistsA(activePath))
			{
				return;
			}

			if (MoveFileA(activePath.c_str(), disabledPath.c_str()))
			{
				_MESSAGE("Weapon Unlocked VR: disabled %s for this install (renamed to %s%s). "
					"moreHUD stays off while Weapon Unlocked VR 2H proxies are active.",
					kMoreHudDllName, kMoreHudDllName, kMoreHudDisabledSuffix);
				return;
			}

			_MESSAGE("Weapon Unlocked VR: %s is already loaded this session - will apply a runtime guard patch instead. "
				"For a full disable, quit the game and ensure moreHUD is renamed before SKSE loads it.",
				kMoreHudDllName);
		}

		bool PatchMoreHudInventoryNullGuard(HMODULE moreHudModule)
		{
			if (!moreHudModule)
			{
				return false;
			}

			uint8_t* patchSite = reinterpret_cast<uint8_t*>(moreHudModule) + kMoreHudInventoryNullGuardRva;
			if (memcmp(patchSite, kMoreHudInventoryNullGuardExpected, sizeof(kMoreHudInventoryNullGuardExpected)) != 0)
			{
				_MESSAGE("Weapon Unlocked VR: moreHUD runtime guard skipped (unexpected code at +%X - plugin version may differ).",
					static_cast<unsigned>(kMoreHudInventoryNullGuardRva));
				return false;
			}

			DWORD oldProtect = 0;
			if (!VirtualProtect(patchSite, sizeof(kMoreHudInventoryNullGuardPatched), PAGE_EXECUTE_READWRITE, &oldProtect))
			{
				return false;
			}

			memcpy(patchSite, kMoreHudInventoryNullGuardPatched, sizeof(kMoreHudInventoryNullGuardPatched));
			VirtualProtect(patchSite, sizeof(kMoreHudInventoryNullGuardPatched), oldProtect, &oldProtect);
			FlushInstructionCache(GetCurrentProcess(), patchSite, sizeof(kMoreHudInventoryNullGuardPatched));

			_MESSAGE("Weapon Unlocked VR: applied moreHUD runtime null-guard patch (+ %X).", static_cast<unsigned>(kMoreHudInventoryNullGuardRva));
			return true;
		}

		void TryPatchLoadedMoreHud()
		{
			// [Compatibility] PatchMoreHUD = 0 skips the byte patch (the patch itself is unchanged).
			if (patchMoreHud == 0)
			{
				return;
			}

			HMODULE moreHudModule = GetModuleHandleA(kMoreHudDllName);
			if (!moreHudModule)
			{
				return;
			}

			PatchMoreHudInventoryNullGuard(moreHudModule);
		}
	}

	void HandleMoreHudCompatibilityEarly()
	{
		std::string pluginsDir;
		if (!GetSksePluginsDirectory(pluginsDir))
		{
			return;
		}

		if (IsFalseEdgeVRPresent())
		{
			TryRestoreMoreHudOnDisk(pluginsDir);
			return;
		}

		if (!ShouldManageMoreHud())
		{
			return;
		}

		TryDisableMoreHudOnDisk(pluginsDir);
		TryPatchLoadedMoreHud();
	}

	void HandleMoreHudCompatibilityLate()
	{
		if (!ShouldManageMoreHud())
		{
			return;
		}

		TryPatchLoadedMoreHud();
	}
}
