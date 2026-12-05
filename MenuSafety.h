#pragma once

namespace BarebonesVR
{
	// True when any menu that takes over controller input is open (container, inventory, magic,
	// barter, dialogue, crafting, map, ...). Backup guard for controller reads and haptics; the
	// primary fix is ControllerStateCache (we never call GetControllerState ourselves).
	bool IsInputCapturingMenuOpen();

	// True while a menu that shows or edits the player's inventory is open: container, barter, gift,
	// inventory. Our AddItem / RemoveItem / EquipItem work must not run while one of these is up,
	// because the menu holds pointers into the same inventory entries.
	bool IsInventoryMutatingMenuOpen();

	// Registers the [menu] open/close trace sink ([Diagnostics] ContainerTrace = 1). Call after
	// the menu manager exists (kMessage_DataLoaded).
	void RegisterMenuSafety();

	// [inv] trace for our inventory tasks ([Diagnostics] ContainerTrace = 1). Rate-limited per task
	// name so per-frame re-queues don't flood the log.
	void TraceInventoryTask(const char* taskName, bool deferred);
}

// Put at the very top of an inventory-mutating TaskDelegate::Run(). While an inventory-mutating menu
// is open, re-queues a copy of the task (unchanged, so frame counters don't advance) for the next
// frame and returns. The task runs normally once the menu closes. Needs g_task in scope.
#define WUVR_DEFER_TASK_WHILE_INVENTORY_MENU_OPEN(TaskType)                 \
	do                                                                     \
	{                                                                      \
		if (::BarebonesVR::IsInventoryMutatingMenuOpen() && g_task)        \
		{                                                                  \
			::BarebonesVR::TraceInventoryTask(#TaskType, true);            \
			g_task->AddTask(new TaskType(*this));                          \
			return;                                                        \
		}                                                                  \
		::BarebonesVR::TraceInventoryTask(#TaskType, false);               \
	} while (0)
