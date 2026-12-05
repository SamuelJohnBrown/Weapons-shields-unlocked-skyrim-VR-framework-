#include "MenuSafety.h"

#include "config.h"

#include "skse64/GameEvents.h"
#include "skse64/GameMenus.h"

#include <Windows.h>
#include <mutex>
#include <string>
#include <unordered_map>

namespace BarebonesVR
{
	namespace
	{
		bool IsAnyMenuOpen(BSFixedString* const* menus, size_t count)
		{
			MenuManager* mm = MenuManager::GetSingleton();
			if (!mm)
			{
				return false;
			}
			for (size_t i = 0; i < count; ++i)
			{
				if (menus[i] && mm->IsMenuOpen(menus[i]))
				{
					return true;
				}
			}
			return false;
		}

		// Menu stack is checked by name (MenuManager::IsMenuOpen, a locked table lookup) rather than
		// MenuManager's flag counters: in VR the world stays live so crafting stations never set the
		// pause flag, while other counters are non-zero during normal gameplay (always-open overlays).
		class MenuTraceSink : public BSTEventSink<MenuOpenCloseEvent>
		{
		public:
			static MenuTraceSink* GetSingleton()
			{
				static MenuTraceSink instance;
				return &instance;
			}

			virtual EventResult ReceiveEvent(MenuOpenCloseEvent* evn, EventDispatcher<MenuOpenCloseEvent>* /*dispatcher*/) override
			{
				if (evn && containerTrace)
				{
					LOG_TRACE("Weapon Unlocked VR: [menu] %s %s (inventoryMenuOpen=%d inputMenuOpen=%d)",
						evn->opening ? "open" : "close",
						evn->menuName.data ? evn->menuName.data : "?",
						IsInventoryMutatingMenuOpen() ? 1 : 0,
						IsInputCapturingMenuOpen() ? 1 : 0);
				}
				return kEvent_Continue;
			}
		};

		std::mutex s_traceMutex;
		std::unordered_map<std::string, ULONGLONG> s_lastTaskTrace;
		constexpr ULONGLONG kTaskTraceIntervalMs = 250;
	}

	bool IsInputCapturingMenuOpen()
	{
		UIStringHolder* strs = UIStringHolder::GetSingleton();
		if (!strs)
		{
			return false;
		}

		// Every menu that takes over controller input and would route it through SkyUI-VR. None of
		// them are open during normal gameplay.
		BSFixedString* const menus[] = {
			&strs->containerMenu,
			&strs->inventoryMenu,
			&strs->magicMenu,
			&strs->barterMenu,
			&strs->giftMenu,
			&strs->favoritesMenu,
			&strs->craftingMenu,
			&strs->dialogueMenu,
			&strs->journalMenu,
			&strs->bookMenu,
			&strs->mapMenu,
			&strs->statsMenu,
			&strs->lockpickingMenu,
			&strs->trainingMenu,
			&strs->tweenMenu,
			&strs->sleepWaitMenu,
			&strs->levelUpMenu,
			&strs->quantityMenu,
			&strs->messageBoxMenu,
			&strs->raceSexMenu,
		};
		return IsAnyMenuOpen(menus, sizeof(menus) / sizeof(menus[0]));
	}

	bool IsInventoryMutatingMenuOpen()
	{
		UIStringHolder* strs = UIStringHolder::GetSingleton();
		if (!strs)
		{
			return false;
		}

		BSFixedString* const menus[] = {
			&strs->containerMenu,
			&strs->barterMenu,
			&strs->giftMenu,
			&strs->inventoryMenu,
		};
		return IsAnyMenuOpen(menus, sizeof(menus) / sizeof(menus[0]));
	}

	void RegisterMenuSafety()
	{
		MenuManager* mm = MenuManager::GetSingleton();
		if (!mm)
		{
			_MESSAGE("Weapon Unlocked VR: [menu] MenuManager unavailable - menu trace sink not registered.");
			return;
		}
		mm->MenuOpenCloseEventDispatcher()->AddEventSink(MenuTraceSink::GetSingleton());
		if (containerTrace)
		{
			LOG_TRACE("Weapon Unlocked VR: [menu] ContainerTrace enabled - logging menu open/close, inventory tasks and first controller-cache updates.");
		}
	}

	void TraceInventoryTask(const char* taskName, bool deferred)
	{
		if (!containerTrace || !taskName)
		{
			return;
		}

		std::string key(taskName);
		key += deferred ? "|d" : "|r";
		const ULONGLONG now = GetTickCount64();
		{
			std::lock_guard<std::mutex> lock(s_traceMutex);
			ULONGLONG& last = s_lastTaskTrace[key];
			if (last != 0 && now - last < kTaskTraceIntervalMs)
			{
				return;
			}
			last = now;
		}

		LOG_TRACE("Weapon Unlocked VR: [inv] %s %s (menuOpen=%d)",
			taskName, deferred ? "DEFERRED - inventory menu open" : "run", IsInventoryMutatingMenuOpen() ? 1 : 0);
	}
}
