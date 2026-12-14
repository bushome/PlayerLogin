// PluginGuards.h - RAII guards for AsaApi (ASA) and AseApi (ASE) server plugins.
//
// Implements the "RAII and resource ownership" section of the plugin standard
// (C:\Dev\Dev-Notes\Claude memory context\topics\asaapi-plugin-builds.md).
// The same file works in ASA/src and ASE/src: the API namespace is picked automatically
// (AsaApi when AsaApiModUtils.hpp is on the include path, ArkApi otherwise). Define
// PLUGIN_GUARDS_ASA or PLUGIN_GUARDS_ASE to force one.
//
// What is here:
//   HookGuard          SetHook in the constructor (throws if it fails), DisableHook in the destructor
//   Registration       a console / RCON / chat command or a timer / tick / chat-message callback,
//                      removed in the destructor; made by ConsoleCommand(), RconCommand(),
//                      ChatCommand(), TimerCallback(), TickCallback(), ChatMessageCallback()
//   Guarded()          runs a callable, logs any exception and returns a fallback instead
//   StartThread()      std::jthread whose body can't let an exception escape
//   SleepFor()         a wait that ends early when the thread is asked to stop
//   UniqueHandle, UniqueModule, UniqueFile   Windows handle, LoadLibrary module and FILE* owners
// MariaDB owners live in MysqlGuards.h, so plugins without libmariadb don't need its headers.
//
// Intended shape of a plugin (members are destroyed in reverse order, so registrations go last):
//
//   struct PluginState
//   {
//       Config config;                                  // destroyed last
//       std::jthread worker;                            // stopped and joined before config goes
//       PluginGuards::HookGuard login_hook;             // removed before the worker is stopped
//       PluginGuards::Registration reload_command;      // removed first
//   };
//
//   static std::unique_ptr<PluginState> g_state;        // the only non-trivial namespace-scope object
//
//   extern "C" __declspec(dllexport) void Plugin_Init()
//   {
//       auto state = std::make_unique<PluginState>();
//       state->config = LoadConfig();
//       state->worker = PluginGuards::StartThread("MyPlugin worker", [](std::stop_token stop) { ... });
//       state->login_hook = PluginGuards::HookGuard("AShooterGameMode.HandleNewPlayer_Implementation",
//                                                   &Hook_HandleNewPlayer, &HandleNewPlayer_original);
//       state->reload_command = PluginGuards::ConsoleCommand("MyPlugin.Reload", &OnReloadCommand);
//       g_state = std::move(state);      // publish only once everything succeeded; a throw above
//   }                                    // unwinds the local state and removes what was registered
//
//   extern "C" __declspec(dllexport) void Plugin_Unload()
//   {
//       g_state.reset();                 // safe after a failed init too: then it's already empty
//   }
//
// Detours and callbacks read g_state and treat null as "not running": they can fire after a
// registration is made but before g_state is published, and unique_ptr::reset clears the pointer
// before it destroys the old state.

#pragma once

#include <ICommands.h>
#include <IHooks.h>
#include <Logger/Logger.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>

#if defined(PLUGIN_GUARDS_ASA)
#define PLUGIN_GUARDS_API_NAMESPACE ::AsaApi
#elif defined(PLUGIN_GUARDS_ASE)
#define PLUGIN_GUARDS_API_NAMESPACE ::ArkApi
#elif __has_include(<AsaApiModUtils.hpp>)
#define PLUGIN_GUARDS_API_NAMESPACE ::AsaApi
#else
#define PLUGIN_GUARDS_API_NAMESPACE ::ArkApi
#endif

namespace PluginGuards
{
	namespace Api = PLUGIN_GUARDS_API_NAMESPACE;

	namespace Detail
	{
		// Logging must never throw out of a destructor or a catch block.
		template <class... Args>
		void LogError(const char* format, const Args&... args) noexcept
		{
			try
			{
				Log::GetLog()->error(format, args...);
			}
			catch (...)
			{
			}
		}
	}

	// ---------------------------------------------------------------------------------------------
	// Exceptions
	// ---------------------------------------------------------------------------------------------

	// Runs body(). If it throws, logs the exception under `where` and returns on_error() instead.
	// on_error must not throw and must return the same type as body.
	//
	// In a hook detour, keep the call to the original outside Guarded so it runs exactly once on
	// every path:
	//   bool allowed = PluginGuards::Guarded("Hook_X", [&] { return MayPlace(player); },
	//                                        [] { return false; });     // fail closed
	//   return allowed ? X_original(self, args...) : false;
	template <class Body, class OnError>
	auto Guarded(const char* where, Body&& body, OnError&& on_error) -> decltype(body())
	{
		static_assert(std::is_same_v<decltype(body()), decltype(on_error())>,
			"Guarded: body and on_error must return the same type");
		try
		{
			return std::forward<Body>(body)();
		}
		catch (const std::exception& error)
		{
			Detail::LogError("{}: {}", where, error.what());
		}
		catch (...)
		{
			Detail::LogError("{}: unknown exception", where);
		}
		return std::forward<OnError>(on_error)();
	}

	// ---------------------------------------------------------------------------------------------
	// Hooks
	// ---------------------------------------------------------------------------------------------

	// Owns one hook. The constructor installs it and throws std::runtime_error if SetHook fails,
	// so a plugin building its state in a local variable rolls back the hooks already installed.
	// The destructor disables it. An empty guard (default-constructed or moved-from) does nothing.
	class HookGuard
	{
	public:
		HookGuard() noexcept = default;

		template <class Detour, class Original>
		HookGuard(std::string function_name, Detour detour, Original** original)
		{
			static_assert(std::is_pointer_v<Detour>, "HookGuard: pass the detour as &Function");
			const auto detour_address = reinterpret_cast<LPVOID>(detour);
			if (!Api::GetHooks().SetHook(function_name, detour_address, original))
				throw std::runtime_error("SetHook failed for " + function_name);
			function_name_ = std::move(function_name);
			detour_ = detour_address;
		}

		HookGuard(const HookGuard&) = delete;
		HookGuard& operator=(const HookGuard&) = delete;

		HookGuard(HookGuard&& other) noexcept
			: function_name_(std::move(other.function_name_)),
			  detour_(std::exchange(other.detour_, nullptr))
		{
		}

		HookGuard& operator=(HookGuard&& other) noexcept
		{
			if (this != &other)
			{
				Reset();
				function_name_ = std::move(other.function_name_);
				detour_ = std::exchange(other.detour_, nullptr);
			}
			return *this;
		}

		~HookGuard() { Reset(); }

		[[nodiscard]] bool Installed() const noexcept { return detour_ != nullptr; }

		// Disables the hook now. Safe to call more than once.
		void Reset() noexcept
		{
			if (detour_ == nullptr)
				return;
			try
			{
				if (!Api::GetHooks().DisableHook(function_name_, detour_))
					Detail::LogError("PluginGuards: DisableHook failed for {}", function_name_);
			}
			catch (...)
			{
				Detail::LogError("PluginGuards: DisableHook threw for {}", function_name_);
			}
			detour_ = nullptr;
			function_name_.clear();
		}

	private:
		std::string function_name_;
		LPVOID detour_ = nullptr;
	};

	// ---------------------------------------------------------------------------------------------
	// Commands and callbacks
	// ---------------------------------------------------------------------------------------------

	// Owns one registration with the API's ICommands. Made by the factory functions below; the
	// destructor calls the matching Remove... function. An empty registration does nothing.
	class Registration
	{
	public:
		using Remover = bool (Api::ICommands::*)(const FString&);

		Registration() noexcept = default;

		Registration(FString id, Remover remover) noexcept
			: id_(std::move(id)), remover_(remover)
		{
		}

		Registration(const Registration&) = delete;
		Registration& operator=(const Registration&) = delete;

		Registration(Registration&& other) noexcept
			: id_(std::move(other.id_)), remover_(std::exchange(other.remover_, nullptr))
		{
		}

		Registration& operator=(Registration&& other) noexcept
		{
			if (this != &other)
			{
				Reset();
				id_ = std::move(other.id_);
				remover_ = std::exchange(other.remover_, nullptr);
			}
			return *this;
		}

		~Registration() { Reset(); }

		[[nodiscard]] bool Registered() const noexcept { return remover_ != nullptr; }

		// Removes the registration now. Safe to call more than once.
		void Reset() noexcept
		{
			if (remover_ == nullptr)
				return;
			try
			{
				if (!(Api::GetCommands().*remover_)(id_))
					Detail::LogError("PluginGuards: removing {} failed", id_.ToString());
			}
			catch (...)
			{
				Detail::LogError("PluginGuards: removing a command or callback threw");
			}
			remover_ = nullptr;
		}

	private:
		FString id_;
		Remover remover_ = nullptr;
	};

	// Each factory copies the name first, registers, then hands the copy to the Registration, so
	// nothing that can throw runs between a successful Add... and the guard that undoes it.
	// Callbacks are stored by the API: capture by value (no `this`, no locals by reference).

	template <class Callback>
	[[nodiscard]] Registration ConsoleCommand(const FString& command, Callback&& callback)
	{
		FString id = command;
		Api::GetCommands().AddConsoleCommand(id, std::forward<Callback>(callback));
		return Registration(std::move(id), &Api::ICommands::RemoveConsoleCommand);
	}

	template <class Callback>
	[[nodiscard]] Registration RconCommand(const FString& command, Callback&& callback)
	{
		FString id = command;
		Api::GetCommands().AddRconCommand(id, std::forward<Callback>(callback));
		return Registration(std::move(id), &Api::ICommands::RemoveRconCommand);
	}

	template <class Callback>
	[[nodiscard]] Registration ChatCommand(const FString& command, Callback&& callback)
	{
		FString id = command;
		Api::GetCommands().AddChatCommand(id, std::forward<Callback>(callback));
		return Registration(std::move(id), &Api::ICommands::RemoveChatCommand);
	}

	template <class Callback>
	[[nodiscard]] Registration TimerCallback(const FString& id, Callback&& callback)
	{
		FString key = id;
		Api::GetCommands().AddOnTimerCallback(key, std::forward<Callback>(callback));
		return Registration(std::move(key), &Api::ICommands::RemoveOnTimerCallback);
	}

	template <class Callback>
	[[nodiscard]] Registration TickCallback(const FString& id, Callback&& callback)
	{
		FString key = id;
		Api::GetCommands().AddOnTickCallback(key, std::forward<Callback>(callback));
		return Registration(std::move(key), &Api::ICommands::RemoveOnTickCallback);
	}

	template <class Callback>
	[[nodiscard]] Registration ChatMessageCallback(const FString& id, Callback&& callback)
	{
		FString key = id;
		Api::GetCommands().AddOnChatMessageCallback(key, std::forward<Callback>(callback));
		return Registration(std::move(key), &Api::ICommands::RemoveOnChatMessageCallback);
	}

	// ---------------------------------------------------------------------------------------------
	// Threads
	// ---------------------------------------------------------------------------------------------

	// Starts a std::jthread running body(stop_token). An exception leaving body is logged under
	// `name` instead of terminating the server. The jthread is stopped and joined when it is
	// destroyed, so keep it in the plugin state, never detach it. `name` must be a string literal.
	template <class Body>
	[[nodiscard]] std::jthread StartThread(const char* name, Body&& body)
	{
		return std::jthread(
			[name, task = std::forward<Body>(body)](std::stop_token stop) mutable noexcept
			{
				Guarded(name, [&] { task(stop); }, [] {});
			});
	}

	// Waits up to `duration`. Returns false as soon as a stop is requested (also when it already
	// was), true when the full time passed. Use it for a worker's idle wait:
	//   while (PluginGuards::SleepFor(stop, std::chrono::seconds(5))) { DoWork(); }
	template <class Rep, class Period>
	bool SleepFor(const std::stop_token& stop, std::chrono::duration<Rep, Period> duration)
	{
		std::mutex mutex;
		std::condition_variable_any wake;
		std::unique_lock lock(mutex);
		wake.wait_for(lock, stop, duration, [] { return false; });
		return !stop.stop_requested();
	}

	// ---------------------------------------------------------------------------------------------
	// Windows handles and C files
	// ---------------------------------------------------------------------------------------------

	struct HandleCloser
	{
		void operator()(HANDLE handle) const noexcept
		{
			if (handle != nullptr && handle != INVALID_HANDLE_VALUE)
				CloseHandle(handle);
		}
	};

	// Owns a kernel HANDLE (event, file, thread, ...). Use AdoptHandle so that
	// INVALID_HANDLE_VALUE (what CreateFile returns on failure) becomes an empty owner.
	using UniqueHandle = std::unique_ptr<std::remove_pointer_t<HANDLE>, HandleCloser>;

	[[nodiscard]] inline UniqueHandle AdoptHandle(HANDLE handle) noexcept
	{
		return UniqueHandle(handle == INVALID_HANDLE_VALUE ? nullptr : handle);
	}

	struct ModuleFreer
	{
		void operator()(HMODULE module) const noexcept { FreeLibrary(module); }
	};

	// Owns a module from LoadLibrary. Never put a GetModuleHandleW result in it: that one isn't owned.
	using UniqueModule = std::unique_ptr<std::remove_pointer_t<HMODULE>, ModuleFreer>;

	struct FileCloser
	{
		void operator()(std::FILE* file) const noexcept { std::fclose(file); }
	};

	// Owns a FILE*. Prefer std::ifstream / std::ofstream; this is for C APIs that need a FILE*.
	using UniqueFile = std::unique_ptr<std::FILE, FileCloser>;
}

#undef PLUGIN_GUARDS_API_NAMESPACE
