#include "swapdropandholdreduxinterface001.h"

// Consumer-side fetcher for the Swap Drop & Hold Redux mod-support API.
// Fetch only after kMessage_PostPostLoad (the provider may not be in the plugin
// list before that). Returns nullptr when Swap Drop & Hold Redux is not loaded.

namespace SwapDropAndHoldReduxAPI
{
	namespace
	{
		struct SwapDropMessage
		{
			enum : std::uint32_t { kMessage_GetInterface = 0x5D4A4811u };
			void* (*GetApiFunction)(unsigned int revisionNumber) = nullptr;
		};
	}

	ISwapDropAndHoldReduxInterface001* GetSwapDropAndHoldReduxInterface001(
		const PluginHandle& pluginHandle,
		SKSEMessagingInterface* messagingInterface)
	{
		static ISwapDropAndHoldReduxInterface001* cached = nullptr;
		if (cached)
		{
			return cached;
		}
		if (!messagingInterface)
		{
			return nullptr;
		}
		SwapDropMessage message{};
		const bool dispatched = messagingInterface->Dispatch(
			pluginHandle,
			SwapDropMessage::kMessage_GetInterface,
			&message,
			static_cast<UInt32>(sizeof(message)),
			kInterfaceRecipient);
		if (!dispatched || !message.GetApiFunction)
		{
			return nullptr;
		}
		cached = static_cast<ISwapDropAndHoldReduxInterface001*>(message.GetApiFunction(1));
		return cached;
	}
}
