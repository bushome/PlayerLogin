// PlayerLogin - cluster character location tracking for ARK: Survival Evolved (ArkApi / ARK Server API)
//
//  - One character per player across the cluster: the server holding their character is
//    recorded in MariaDB; creating a character anywhere else is blocked.
//  - Duplicate prevention: logging in with a stale copy of the character on any server other
//    than the recorded one gets the player kicked (covers map restores from archives).
//  - Backfill: a player with no record who logs in with an existing character is recorded there.
//  - Obelisk transfers: upload marks the record "in transit", arrival moves it.
//  - Bans (timed / permanent) enforced at login and by a periodic sweep.
//  - Profile verification: each server removes records it owns whose character profile is gone.
//
// Threading: every SQL statement from hooks runs on one background worker thread (DbWorker).
// Results come back to the game thread through GameQueue, drained by the 1 s game-thread tick.
// ASE's API timers can't be cancelled on plugin unload, so all periodic and delayed work runs from
// one OnTimer callback (Tick) that is removed in Plugin_Unload.
// Admin/RCON commands use a second connection on the game thread (single-row primary-key
// statements, issued only when an admin or the Discord bot runs a command).

#include <bit> // AseApi's UE.h uses std::bit_cast without including <bit>
#include <API/ARK/Ark.h>
#include <IHooks.h>
#include <Tools.h>
#include <Logger/Logger.h>
#include <json.hpp>

#include <Windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <ctime>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "Database.h"
#include "Discord.h"

#ifndef PROJECT_NAME
#define PROJECT_NAME "PlayerLogin" // the project file defines it from $(ProjectName)
#endif

namespace fs = std::filesystem;
using namespace PlayerLogin;

// ---------------------------------------------------------------------------------------------
// Config and state
// ---------------------------------------------------------------------------------------------

namespace
{
	struct Messages
	{
		std::string creation_blocked = "Your character was last seen on {server}. Log in there to play it.";
		std::string duplicate_login = "Your character is registered on {server}. You can only log in with it there.";
		std::string banned_permanent = "You are banned from this cluster. Reason: {reason}";
		std::string banned_timed = "You are banned until {expires} UTC. Reason: {reason}";
		std::string record_loading = "Checking your character record. Try again in a moment.";
	};

	struct VerifyConfig
	{
		bool enabled = true;
		int startup_delay_min = 30;
		int interval_min = 30;
		int grace_min = 60;
		int stale_entry_days = 0;  // 0 = off
		int max_removals_per_run = 25;
		std::string profile_dir;   // empty = auto
	};

	struct DiscordConfig
	{
		std::string logins;      // join / leave / new character
		std::string transfers;   // obelisk upload / arrival
		std::string duplicates;  // blocked creation, duplicate kicks, verification removals
		std::string moderation;  // ban / unban / reset commands, ban kicks
	};

	struct Config
	{
		DbConfig db;
		VerifyConfig verify;
		DiscordConfig discord;
		Messages msg;
	};

	// What we know about one online player (game thread only).
	struct PlayerEntry
	{
		bool loaded = false;           // record query has come back
		bool loading = false;          // record query is queued: one at a time, however long the database is away
		bool kicked = false;           // ban or duplicate kick issued; never claim
		// Pending kick: the reason is shown in-game first, then the player is disconnected.
		// The kick alone gives the player no readable reason, so it is always shown first.
		std::string kick_msg;
		bool kick_notified = false;
		std::chrono::steady_clock::time_point kick_scheduled_at{};
		std::chrono::steady_clock::time_point kick_notified_at{};
		bool spawn_blocked = false;            // stopped at login: never entered the world
		unsigned long long data_player_id = 0; // PlayerDataID from saved data at login (pawn not spawned yet)
		std::string last_name;                 // last known character name, for "Left" after an upload
		std::string written_name;              // name and tribe last written to the characters row
		std::string written_tribe;
		bool had_data_at_login = false;// a character profile existed on this server when they joined
		bool has_row = false;
		std::string row_server;
		unsigned long long row_player_id = 0;
		bool row_in_transit = false;
		long long checked_at = 0;              // database time when the record was read
		std::chrono::steady_clock::time_point joined_at = std::chrono::steady_clock::now();
	};

	Config g_cfg;
	std::string g_server_key;         // identity of this server in the database
	fs::path g_profile_dir;           // where this server's .arkprofile files live
	std::atomic<bool> g_alive{ false };
	bool g_this_excluded = false;     // game thread

	GameQueue g_game_queue;
	std::unique_ptr<DbWorker> g_worker;
	std::unique_ptr<Db> g_cmd_db;     // game-thread connection for admin/RCON commands
	Discord g_discord;
	std::unordered_map<std::string, PlayerEntry> g_players; // keyed by SteamID64 (decimal string)

	// "This character now lives here", not written yet because the database failed. Kept until it is written, also
	// after the player leaves: otherwise the record names the old server, this one refuses them as a duplicate, and
	// the old one lets them create a second character.
	struct LostClaim
	{
		unsigned long long player_id = 0;
		std::string from;          // server the record named before, empty if there was none
		long long checked_at = 0;  // database time when that was read
		bool writing = false;
	};
	std::unordered_map<std::string, LostClaim> g_lost_claims; // game thread
	// Players who joined without a character here (and when, local time), until one of theirs is recorded here. If they
	// come back with one while their record is still in transit, it was downloaded here and never recorded: they left
	// before spawning, or this map went down first. Game thread.
	std::map<std::string, long long> g_joined_without_character;
	bool g_world_ready = false;                              // game thread
	long long g_tick = 0;
	std::chrono::steady_clock::time_point g_verify_next = std::chrono::steady_clock::time_point::max();

	// -----------------------------------------------------------------------------------------
	// Small helpers
	// -----------------------------------------------------------------------------------------

	std::string Lower(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		return s;
	}

	std::string ToStd(const FString& s) { return s.ToString(); }
	FString ToF(const std::string& s) { return FString(ArkApi::Tools::Utf8Decode(s)); }

	// SteamID64: 17 decimal digits starting with 7656119.
	bool IsSteamId(const std::string& s)
	{
		if (s.size() != 17 || s.rfind("7656119", 0) != 0)
			return false;
		return std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
	}

	std::string Replace(std::string text, const std::string& token, const std::string& value)
	{
		for (size_t pos = text.find(token); pos != std::string::npos; pos = text.find(token, pos + value.size()))
			text.replace(pos, token.size(), value);
		return text;
	}

	std::string IdOf(AController* pc)
	{
		if (!pc)
			return {};
		const uint64 id = ArkApi::IApiUtils::GetSteamIdFromController(pc);
		return id ? std::to_string(id) : std::string();
	}

	AShooterPlayerController* FindById(const std::string& sid)
	{
		try { return ArkApi::GetApiUtils().FindPlayerFromSteamId(std::stoull(sid)); }
		catch (...) { return nullptr; }
	}

	// Server-local wall clock, for Discord messages.
	std::string Stamp()
	{
		const std::time_t t = std::time(nullptr);
		std::tm lt{};
		gmtime_s(&lt, &t); // UTC regardless of the machine's time zone
		char buf[32];
		std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
		return buf;
	}

	std::string FormatUnix(long long unix_seconds)
	{
		const std::time_t t = static_cast<std::time_t>(unix_seconds);
		std::tm lt{};
		gmtime_s(&lt, &t); // UTC regardless of the machine's time zone
		char buf[32];
		std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &lt);
		return buf;
	}

	std::string Duration(std::chrono::steady_clock::duration d)
	{
		const long long s = std::chrono::duration_cast<std::chrono::seconds>(d).count();
		return std::to_string(s / 3600) + "h " + std::to_string((s / 60) % 60) + "m " + std::to_string(s % 60) + "s";
	}

	// One Discord event block for an online player. Safe to call while the controller is valid.
	// name_hint: character name from saved player data, for events before the pawn has spawned
	// (at login the controller has no character yet, so the name lookup comes back empty).
	std::string PlayerEvent(const std::string& event, AShooterPlayerController* pc, const std::string& sid,
		const std::vector<std::string>& extra = {}, const std::string& name_hint = "")
	{
		std::string character = pc ? ToStd(ArkApi::IApiUtils::GetCharacterName(pc)) : "";
		if (character.empty())
			character = name_hint;
		std::string platform, tribe;
		if (pc)
		{
			if (auto* ps = static_cast<AShooterPlayerState*>(pc->PlayerStateField()))
			{
				platform = ToStd(ps->PlayerNameField());
				if (ps->IsInTribe() && ps->MyTribeDataField())
					tribe = ToStd(ps->MyTribeDataField()->TribeNameField());
			}
		}
		const unsigned long long pid = pc ? ArkApi::IApiUtils::GetPlayerID(pc) : 0;

		std::string out = "[Event] " + event + "\n[Server] " + g_server_key
			+ "\n[Player] " + (character.empty() ? "(no character)" : character)
			+ (pid ? " (" + std::to_string(pid) + ")" : "")
			+ "\n[Steam Name] " + (platform.empty() ? "?" : platform)
			+ "\n[SteamID] " + sid;
		if (!tribe.empty())
			out += "\n[Tribe] " + tribe;
		for (const auto& line : extra)
			out += "\n" + line;
		out += "\n[Timestamp] " + Stamp();
		return out;
	}

	unsigned long long ToU64(const std::optional<std::string>& v)
	{
		if (!v || v->empty())
			return 0;
		try { return std::stoull(*v); }
		catch (...) { return 0; }
	}

	long long ToI64(const std::optional<std::string>& v)
	{
		if (!v || v->empty())
			return 0;
		try { return std::stoll(*v); }
		catch (...) { return 0; }
	}

	AShooterGameMode* GameMode() { return ArkApi::GetApiUtils().GetShooterGameMode(); }

	void Kick(AShooterPlayerController* pc, const std::string& reason)
	{
		if (!pc || !GameMode())
			return;
		Log::GetLog()->info("Kicking {}: {}", IdOf(pc), reason);
		FString msg = ToF(reason);
		GameMode()->KickPlayerController(pc, &msg);
	}

	void Notify(AShooterPlayerController* pc, const std::string& text)
	{
		if (!pc)
			return;
		const FString msg = ToF(text);
		ArkApi::GetApiUtils().SendNotification(pc, FLinearColor(1.0f, 0.35f, 0.35f, 1.0f), 1.3f, 12.0f, nullptr, L"{}", *msg);
		ArkApi::GetApiUtils().SendServerMessage(pc, FLinearColor(1.0f, 0.35f, 0.35f, 1.0f), L"{}", *msg);
	}

	// ASE has no plugin-callable center dialog, so the message-of-the-day box (top center) is used
	// for the same purpose: title + reason, shown for 15 s. Players can't dismiss it to the main
	// menu, so refused logins are disconnected by the server after a short read time.
	void Dialog(AShooterPlayerController* pc, const std::string& title, const std::string& text, bool /*to_main_menu*/)
	{
		if (!pc)
			return;
		FString motd = ToF(title + "\n\n" + text);
		pc->ClientNotifyMessageOfTheDay(&motd, 15.0f);
	}

	const char* kTitleBlocked = "Character creation blocked";

	// Show the reason, then disconnect a few seconds later (see PlayerEntry::kick_msg).
	void ScheduleKick(const std::string& sid, AShooterPlayerController* pc, const std::string& reason);

	std::string BanMessage(const Messages& msg, long long expires, const std::string& expires_text, const std::string& reason)
	{
		const std::string base = expires == 0 ? msg.banned_permanent : msg.banned_timed;
		return Replace(Replace(base, "{reason}", reason), "{expires}", expires_text);
	}

	// Directory of this DLL (the plugin folder).
	fs::path PluginDir()
	{
		HMODULE module = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&PluginDir), &module);
		wchar_t buf[MAX_PATH]{};
		GetModuleFileNameW(module, buf, MAX_PATH);
		return fs::path(buf).parent_path();
	}

	// -ServerKey=Value from the process command line, if present.
	std::string ServerKeyFromCommandLine()
	{
		const std::wstring cmd = GetCommandLineW();
		std::wstring lower = cmd;
		std::transform(lower.begin(), lower.end(), lower.begin(), ::towlower);
		const std::wstring needle = L"-serverkey=";
		const size_t pos = lower.find(needle);
		if (pos == std::wstring::npos)
			return {};

		size_t start = pos + needle.size();
		std::wstring value;
		if (start < cmd.size() && cmd[start] == L'"')
		{
			const size_t end = cmd.find(L'"', start + 1);
			value = cmd.substr(start + 1, end == std::wstring::npos ? std::wstring::npos : end - start - 1);
		}
		else
		{
			const size_t end = cmd.find_first_of(L" \t\"?", start);
			value = cmd.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
		}
		return ArkApi::Tools::Utf8Encode(value);
	}

	std::string MapName()
	{
		UWorld* world = ArkApi::GetApiUtils().GetWorld();
		if (!world)
			return {};
		FString name;
		world->GetMapName(&name);
		return ToStd(name);
	}

	// -----------------------------------------------------------------------------------------
	// Config loading
	// -----------------------------------------------------------------------------------------

	// Reads config.json into a new Config. Throws on a missing file or invalid JSON, so a failed
	// reload leaves the active settings untouched. config.json may contain // and /* */ comments.
	Config ReadConfig()
	{
		Config cfg;
		const fs::path path = PluginDir() / "config.json";
		std::ifstream file(path);
		if (!file.is_open())
			throw std::runtime_error("Can't open " + path.string());

		const nlohmann::json j = nlohmann::json::parse(file, nullptr, true, true);

		const auto& m = j.at("Mysql");
		cfg.db.host = m.value("Host", "127.0.0.1");
		cfg.db.port = m.value("Port", 3306u);
		cfg.db.user = m.value("User", "");
		cfg.db.password = m.value("Password", "");
		cfg.db.database = m.value("Database", "playerlogin");
		cfg.db.ssl = m.value("Ssl", false);

		if (j.contains("Verification"))
		{
			const auto& v = j["Verification"];
			cfg.verify.enabled = v.value("Enabled", true);
			cfg.verify.startup_delay_min = std::max(1, v.value("StartupDelayMinutes", 30));
			cfg.verify.interval_min = std::max(5, v.value("IntervalMinutes", 30));
			cfg.verify.grace_min = std::max(20, v.value("GraceMinutes", 60));
			cfg.verify.stale_entry_days = std::max(0, v.value("StaleEntryDays", 0));
			cfg.verify.max_removals_per_run = std::max(1, v.value("MaxRemovalsPerRun", 25));
			cfg.verify.profile_dir = v.value("ProfileDirectory", "");
		}

		if (j.contains("Discord"))
		{
			const auto& d = j["Discord"];
			cfg.discord.logins = d.value("LoginsWebhook", "");
			cfg.discord.transfers = d.value("TransfersWebhook", "");
			cfg.discord.duplicates = d.value("DuplicatesWebhook", "");
			cfg.discord.moderation = d.value("ModerationWebhook", "");
		}

		if (j.contains("Messages"))
		{
			const auto& msg = j["Messages"];
			cfg.msg.creation_blocked = msg.value("CreationBlocked", cfg.msg.creation_blocked);
			cfg.msg.duplicate_login = msg.value("DuplicateLogin", cfg.msg.duplicate_login);
			cfg.msg.banned_permanent = msg.value("BannedPermanent", cfg.msg.banned_permanent);
			cfg.msg.banned_timed = msg.value("BannedTimed", cfg.msg.banned_timed);
			cfg.msg.record_loading = msg.value("RecordLoading", cfg.msg.record_loading);
		}
		return cfg;
	}

	// -----------------------------------------------------------------------------------------
	// Database jobs (worker thread)
	// -----------------------------------------------------------------------------------------

	const char* kSchema[] = {
		"CREATE TABLE IF NOT EXISTS characters ("
		" steam_id VARCHAR(20) NOT NULL, server_key VARCHAR(64) NOT NULL, player_id BIGINT UNSIGNED NULL,"
		" in_transit TINYINT(1) NOT NULL DEFAULT 0, last_seen BIGINT NOT NULL, created_at BIGINT NOT NULL,"
		" PRIMARY KEY (steam_id), KEY idx_verify (server_key, in_transit, last_seen)"
		") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",

		"CREATE TABLE IF NOT EXISTS bans ("
		" steam_id VARCHAR(20) NOT NULL, expires BIGINT NOT NULL DEFAULT 0, reason VARCHAR(255) NOT NULL DEFAULT '',"
		" banned_at BIGINT NOT NULL, banned_by VARCHAR(64) NOT NULL DEFAULT '', PRIMARY KEY (steam_id)"
		") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",

		"CREATE TABLE IF NOT EXISTS exclusions ("
		" server_key VARCHAR(64) NOT NULL, note VARCHAR(255) NOT NULL DEFAULT '', PRIMARY KEY (server_key)"
		") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",

		"CREATE TABLE IF NOT EXISTS verification_log ("
		" id BIGINT UNSIGNED NOT NULL AUTO_INCREMENT, steam_id VARCHAR(20) NOT NULL, server_key VARCHAR(64) NOT NULL,"
		" player_id BIGINT UNSIGNED NULL, last_seen BIGINT NOT NULL, removed_at BIGINT NOT NULL, reason VARCHAR(255) NOT NULL,"
		" PRIMARY KEY (id), KEY idx_steam (steam_id)"
		") ENGINE=InnoDB DEFAULT CHARSET=utf8mb4",

		// Character and tribe name, kept current while the player is online so other plugins can show
		// offline players by name. Added by ALTER so databases created earlier get them too.
		"ALTER TABLE characters ADD COLUMN IF NOT EXISTS name VARCHAR(128) NOT NULL DEFAULT ''",
		"ALTER TABLE characters ADD COLUMN IF NOT EXISTS tribe_name VARCHAR(128) NOT NULL DEFAULT ''",
	};

	// Shared SQL for "this character now lives on this server".
	std::string ClaimSql(Db& db, const std::string& sid, unsigned long long player_id)
	{
		const std::string key = db.Esc(g_server_key);
		const std::string pid = player_id ? std::to_string(player_id) : "NULL";
		return "INSERT INTO characters (steam_id, server_key, player_id, in_transit, last_seen, created_at) VALUES ('"
			+ db.Esc(sid) + "','" + key + "'," + pid + ",0,UNIX_TIMESTAMP(),UNIX_TIMESTAMP())"
			" ON DUPLICATE KEY UPDATE server_key=VALUES(server_key),"
			" player_id=COALESCE(VALUES(player_id), player_id), in_transit=0, last_seen=UNIX_TIMESTAMP()";
	}

	// Kept in a file next to the plugin, so a restart or crash of this map doesn't lose it, also while the database is away.
	fs::path ArrivalsPath()
	{
		std::string name = g_server_key;
		for (char& c : name)
			if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_')
				c = '_';
		return PluginDir() / ("arrivals-" + name + ".json");
	}

	constexpr long long kArrivalMaxAge = 30LL * 86400;

	void SaveArrivals()
	{
		if (g_server_key.empty())
			return; // saved once the server key is known
		static bool failed = false;
		try
		{
			const fs::path path = ArrivalsPath();
			fs::path temp = path;
			temp += ".tmp";
			{
				std::ofstream out(temp, std::ios::trunc);
				out.exceptions(std::ios::badbit | std::ios::failbit);
				out << nlohmann::json(g_joined_without_character).dump(1);
			}
			fs::rename(temp, path);
			failed = false;
		}
		catch (const std::exception& e)
		{
			if (!std::exchange(failed, true))
				Log::GetLog()->error("PlayerLogin: the arrivals file can't be written: {}", e.what());
		}
	}

	void LoadArrivals()
	{
		try
		{
			std::ifstream in(ArrivalsPath());
			if (in)
				for (const auto& [id, at] : nlohmann::json::parse(in).get<std::map<std::string, long long>>())
					if (std::time(nullptr) - at < kArrivalMaxAge)
						g_joined_without_character.emplace(id, at);
		}
		catch (const std::exception& e)
		{
			Log::GetLog()->error("PlayerLogin: the arrivals file can't be read, starting without it: {}", e.what());
		}
	}

	void ForgetArrival(const std::string& id)
	{
		if (g_joined_without_character.erase(id))
			SaveArrivals();
	}

	void PostClaim(const std::string& sid, LostClaim claim, const char* why)
	{
		if (!g_worker)
			return;
		g_lost_claims.erase(sid); // this one is newer
		g_worker->Post([sid, claim, why](Db& db)
		{
			if (db.Exec(ClaimSql(db, sid, claim.player_id)) >= 0)
			{
				Log::GetLog()->info("{} recorded on {} ({})", sid, g_server_key, why);
				g_game_queue.Post([sid] { ForgetArrival(sid); });
				return;
			}
			Log::GetLog()->error("Claim failed for {}, trying again: {}", sid, db.LastError());
			g_game_queue.Post([sid, claim] { g_lost_claims[sid] = claim; });
		});
	}

	std::atomic<bool> g_tables_done{ false };
	std::atomic<bool> g_tables_busy{ false };
	std::atomic<bool> g_tables_waiting{ false }; // the database couldn't be reached, already logged

	// At start, then every 5 s until the database has been reached once.
	void CreateTables(DbWorker& worker)
	{
		if (g_tables_done || g_tables_busy.exchange(true))
			return;
		worker.Post([](Db& db)
		{
			for (const char* sql : kSchema)
			{
				if (db.Exec(sql) >= 0)
					continue;
				if (!db.Connected())
				{
					if (!g_tables_waiting.exchange(true))
						Log::GetLog()->error("PlayerLogin: the database can't be reached, trying again: {}", db.LastError());
					g_tables_busy = false;
					return;
				}
				Log::GetLog()->error("PlayerLogin: schema setup failed: {}", db.LastError());
			}
			if (g_tables_waiting.exchange(false))
				Log::GetLog()->info("PlayerLogin: database reachable, tables are ready");
			g_tables_done = true;
			g_tables_busy = false;
		});
	}

	// Every 5 s: write claims that failed. Only over the record they were made from: if another server has recorded
	// the player since, that is newer and stays.
	void RetryClaims()
	{
		if (!g_worker)
			return;
		for (auto& [sid, claim] : g_lost_claims)
		{
			if (claim.writing)
				continue;
			claim.writing = true;
			g_worker->Post([sid, claim](Db& db)
			{
				const std::string player = db.Esc(sid), here = db.Esc(g_server_key), from = db.Esc(claim.from);
				const std::string pid = claim.player_id ? std::to_string(claim.player_id) : "NULL";
				// The old server may still have been writing the logout when the record was read, hence the 10 s.
				const bool ok = db.Exec("UPDATE characters SET server_key='" + here + "', player_id=COALESCE(" + pid
					+ ", player_id), in_transit=0, last_seen=UNIX_TIMESTAMP() WHERE steam_id='" + player + "' AND (server_key='" + here
					+ "' OR (server_key='" + from + "' AND last_seen<=" + std::to_string(claim.checked_at + 10) + "))") >= 0
					&& db.Exec("INSERT IGNORE INTO characters (steam_id, server_key, player_id, in_transit, last_seen, created_at) VALUES ('"
						+ player + "','" + here + "'," + pid + ",0,UNIX_TIMESTAMP(),UNIX_TIMESTAMP())") >= 0;
				g_game_queue.Post([sid, ok]
				{
					const auto lost = g_lost_claims.find(sid);
					if (lost == g_lost_claims.end())
						return;
					lost->second.writing = false;
					if (!ok)
						return;
					g_lost_claims.erase(lost);
					ForgetArrival(sid);
					if (const auto it = g_players.find(sid); it != g_players.end())
						it->second.written_name.clear(); // the name goes on the row that exists now
					Log::GetLog()->info("Claim for {} written after the database came back", sid);
				});
			});
		}
	}

	// Record (or re-record) a player here and update the cache.
	void Claim(PlayerEntry& entry, const std::string& sid, unsigned long long player_id, const char* why)
	{
		LostClaim claim{ player_id, entry.has_row ? entry.row_server : std::string(), entry.checked_at };
		entry.has_row = true;
		entry.row_server = g_server_key;
		entry.row_in_transit = false;
		if (player_id)
			entry.row_player_id = player_id;
		entry.written_name.clear();
		entry.written_tribe.clear();
		PostClaim(sid, std::move(claim), why);
	}

	// -----------------------------------------------------------------------------------------
	// Login processing
	// -----------------------------------------------------------------------------------------

	struct LoginResult
	{
		bool ok = false;
		bool excluded = false;
		bool has_row = false;
		std::string server;
		unsigned long long player_id = 0;
		bool in_transit = false;
		long long last_seen = 0;
		long long now = 0;
		bool banned = false;
		long long ban_expires = 0;
		std::string ban_expires_text;
		std::string ban_reason;
	};

	// Game thread: act on a player's record once it has loaded.
	// What the login hook should do with a player whose record is known.
	enum class Gate
	{
		Spawn,               // normal
		Block                // banned or duplicate copy: don't spawn, show reason, disconnect
	};

	// Chat message + center dialog (OK keeps them where they are) after a short delay, so it lands
	// after the screen they're being sent to has opened.
	// --- One-second game-thread tick and delayed tasks (ASE API timers can't be unloaded) ---
	struct DelayedTask
	{
		std::chrono::steady_clock::time_point due;
		std::function<void()> fn;
	};
	std::vector<DelayedTask> g_delayed;

	void Later(int seconds, std::function<void()> fn)
	{
		g_delayed.push_back({ std::chrono::steady_clock::now() + std::chrono::seconds(seconds), std::move(fn) });
	}

	void RunDueTasks()
	{
		const auto now = std::chrono::steady_clock::now();
		std::vector<std::function<void()>> due;
		for (auto it = g_delayed.begin(); it != g_delayed.end();)
		{
			if (it->due <= now)
			{
				due.push_back(std::move(it->fn));
				it = g_delayed.erase(it);
			}
			else
				++it;
		}
		for (auto& fn : due)
		{
			try { fn(); }
			catch (...) {}
		}
	}

	void DelayedNotify(const std::string& sid, const std::string& msg, int seconds)
	{
		Later(seconds, [sid, msg]
		{
			if (!g_alive)
				return;
			AShooterPlayerController* pc = FindById(sid);
			// Already in the world (e.g. they downloaded a transferred character meanwhile): nothing to say.
			if (pc && !pc->GetPlayerCharacter())
			{
				Notify(pc, msg);
				Dialog(pc, kTitleBlocked, msg, false);
			}
		});
	}

	// before_spawn = true: called from the login hook before the character is spawned, so bans and
	// duplicates never enter the world. false: record arrived after spawn (DB was slow/down at login,
	// or plugin reload) and the in-world path is used instead.
	Gate ApplyRecord(const std::string& sid, AShooterPlayerController* pc, PlayerEntry& entry, LoginResult r, bool before_spawn)
	{
		const auto pid = [&]
		{
			const unsigned long long id = ArkApi::IApiUtils::GetPlayerID(pc);
			return id ? id : entry.data_player_id;
		};

		g_this_excluded = r.excluded;

		// Their arrival here is still waiting to be written: go by that, not by the old record.
		if (const auto lost = g_lost_claims.find(sid); lost != g_lost_claims.end())
		{
			if (!r.has_row || r.server == g_server_key || (r.server == lost->second.from && r.last_seen <= lost->second.checked_at + 10))
			{
				r.has_row = true;
				r.server = g_server_key;
				r.in_transit = false;
			}
			else
				g_lost_claims.erase(lost); // recorded somewhere else since
		}

		entry.loaded = true;

		if (r.banned)
		{
			entry.kicked = true;
			entry.spawn_blocked = before_spawn;
			g_discord.Post(Channel::Moderation, PlayerEvent("Banned player kicked on login", pc, sid,
				{ "[Ban] " + (r.ban_expires == 0 ? std::string("permanent") : "until " + r.ban_expires_text + " UTC"),
				  "[Reason] " + r.ban_reason }));
			ScheduleKick(sid, pc, BanMessage(g_cfg.msg, r.ban_expires, r.ban_expires_text, r.ban_reason));
			return before_spawn ? Gate::Block : Gate::Spawn;
		}

		entry.has_row = r.has_row;
		entry.row_server = r.server;
		entry.row_player_id = r.player_id;
		entry.row_in_transit = r.in_transit;
		entry.checked_at = r.now;

		if (r.excluded)
			return Gate::Spawn; // exempt server: no recording, no map lock

		// Optional backstop: an entry untouched for StaleEntryDays no longer locks the player.
		if (entry.has_row && entry.row_server != g_server_key && g_cfg.verify.stale_entry_days > 0
			&& r.now - r.last_seen > static_cast<long long>(g_cfg.verify.stale_entry_days) * 86400)
		{
			Log::GetLog()->info("{}: entry on {} is older than {} days, treating as expired",
				sid, entry.row_server, g_cfg.verify.stale_entry_days);
			entry.has_row = false;
		}

		if (!entry.has_row)
		{
			// Backfill: existing character here and no record anywhere -> it's theirs.
			if (entry.had_data_at_login)
				Claim(entry, sid, pid(), "backfill on login");
			return Gate::Spawn; // no character: creation or download will claim
		}

		if (entry.row_server == g_server_key)
		{
			// Their home server. Re-assert the row (upsert also restores it if verification
			// removed it moments ago) and clear any in-transit flag from a failed upload.
			if (entry.had_data_at_login)
				Claim(entry, sid, pid(), "login");
			return Gate::Spawn;
		}

		// Recorded somewhere else.
		const auto joined = g_joined_without_character.find(sid);
		// Joined after the upload (compared in database time): an old copy from a restored save doesn't pass for the real one.
		if (entry.had_data_at_login && entry.row_in_transit && joined != g_joined_without_character.end()
			&& joined->second + (r.now - std::time(nullptr)) + 60 >= r.last_seen
			&& (!entry.row_player_id || !entry.data_player_id || entry.row_player_id == entry.data_player_id))
		{
			// On its way, and it wasn't here when they last joined: the download finished, but they were gone before
			// they spawned (crash, lost connection, database away). Their own character, not a copy.
			Claim(entry, sid, pid(), "transfer arrival, left before spawning");
			return Gate::Spawn;
		}
		if (entry.had_data_at_login)
		{
			// A copy of their character exists here (old save, restored archive): duplicate.
			entry.kicked = true;
			entry.spawn_blocked = before_spawn;
			g_discord.Post(Channel::Duplicates, PlayerEvent("Duplicate character login blocked", pc, sid,
				{ "[Registered On] " + entry.row_server }));
			ScheduleKick(sid, pc, Replace(g_cfg.msg.duplicate_login, "{server}", entry.row_server));
			return before_spawn ? Gate::Block : Gate::Spawn;
		}

		// No character here: they may be arriving by transfer (download), so say nothing now.
		// Creation stays blocked; the message is shown only if they actually try to create.
		return Gate::Spawn; // no character here, character recorded elsewhere: may download, can't create
	}

	void OnRecordLoaded(const std::string& sid, const LoginResult& r)
	{
		auto it = g_players.find(sid);
		if (it == g_players.end())
			return; // already logged out
		AShooterPlayerController* pc = FindById(sid);
		it->second.loading = false;
		if (!pc)
			return;
		if (!r.ok)
		{
			// Leave entry unloaded: creation stays blocked with the "checking" message, and the
			// reconcile timer retries the load. Never kick on a database error.
			return;
		}
		ApplyRecord(sid, pc, it->second, r, false);
	}

	std::atomic<bool> g_load_failing{ false }; // the last record load failed, already logged. Game thread and worker.

	LoginResult FetchRecord(Db& db, const std::string& sid)
	{
		const std::string player_key = db.Esc(sid);
		const std::string server_key = db.Esc(g_server_key);

		// Start with one row, so players without a character or active ban still get the exclusion and clock.
		const auto rows = db.Query(
			"SELECT c.server_key, c.player_id, c.in_transit, c.last_seen,"
			" b.expires, b.reason, DATE_FORMAT(FROM_UNIXTIME(b.expires), '%Y-%m-%d %H:%i'),"
			" EXISTS(SELECT 1 FROM exclusions WHERE server_key='" + server_key + "'), UNIX_TIMESTAMP()"
			" FROM (SELECT 1) AS login_request"
			" LEFT JOIN characters AS c ON c.steam_id='" + player_key + "'"
			" LEFT JOIN bans AS b ON b.steam_id='" + player_key + "' AND (b.expires=0 OR b.expires>UNIX_TIMESTAMP())");
		if (!rows || rows->empty())
		{
			if (!g_load_failing.exchange(true))
				Log::GetLog()->error("Record load failed for {}, trying again (not logged) until the database answers: {}", sid, db.LastError());
			return {};
		}

		if (g_load_failing.exchange(false))
			Log::GetLog()->info("Player records can be read again");

		const DbRow& row = rows->front();
		LoginResult record;
		record.ok = true;
		record.has_row = row[0].has_value();
		record.server = row[0].value_or("");
		record.player_id = ToU64(row[1]);
		record.in_transit = ToI64(row[2]) != 0;
		record.last_seen = ToI64(row[3]);
		record.banned = row[4].has_value();
		record.ban_expires = ToI64(row[4]);
		record.ban_reason = row[5].value_or("");
		record.ban_expires_text = row[6].value_or("");
		record.excluded = ToI64(row[7]) != 0;
		record.now = ToI64(row[8]);
		return record;
	}

	void QueueRecordLoad(const std::string& sid)
	{
		const auto it = g_players.find(sid);
		if (!g_worker || it == g_players.end() || std::exchange(it->second.loading, true))
			return;
		g_worker->Post([sid](Db& db)
		{
			LoginResult record = FetchRecord(db, sid);
			g_game_queue.Post([sid, record = std::move(record)] { OnRecordLoaded(sid, record); });
		});
	}

	// Game-thread connection, used for the login check and admin/RCON commands.
	Db& CmdDb()
	{
		if (!g_cmd_db)
			g_cmd_db = std::make_unique<Db>(g_cfg.db, std::chrono::seconds(15));
		return *g_cmd_db;
	}

	// -----------------------------------------------------------------------------------------
	// Periodic work
	// -----------------------------------------------------------------------------------------

	template <typename Fn>
	void ForEachOnlinePlayer(Fn&& fn)
	{
		UWorld* world = ArkApi::GetApiUtils().GetWorld();
		if (!world)
			return;
		for (TWeakObjectPtr<APlayerController> weak : world->PlayerControllerListField())
		{
			auto* pc = static_cast<AShooterPlayerController*>(weak.Get());
			if (pc)
				fn(pc);
		}
	}

	void ScheduleKick(const std::string& sid, AShooterPlayerController* pc, const std::string& reason)
	{
		auto it = g_players.find(sid);
		if (it == g_players.end())
		{
			// Not tracked (shouldn't happen for an online player): tell them and kick now.
			Notify(pc, reason);
			Kick(pc, reason);
			return;
		}
		PlayerEntry& entry = it->second;
		entry.kicked = true;
		if (!entry.kick_msg.empty())
			return;
		entry.kick_msg = reason;
		entry.kick_notified = false;
		entry.kick_scheduled_at = std::chrono::steady_clock::now();
	}

	// Every 1 s. A player who was just let in is still on the loading screen and wouldn't see a
	// message, so wait until their character has spawned (or 20 s at most), show the reason as a
	// notification + chat message, then disconnect 4 s later.
	// ASE shows the kick reason itself: the player lands on the main menu with a "Kicked" dialog
	// containing the message. So no in-game message first; just give the client ~2 s to finish
	// joining (so the dialog is delivered), then kick. Retries every 4 s if the disconnect stalls.
	void ProcessKicks()
	{
		const auto now = std::chrono::steady_clock::now();
		std::vector<std::pair<AShooterPlayerController*, std::string>> due;
		for (auto& [sid, entry] : g_players)
		{
			if (entry.kick_msg.empty())
				continue;
			AShooterPlayerController* pc = FindById(sid);
			if (!pc)
				continue;

			const auto since = now - (entry.kick_notified ? entry.kick_notified_at : entry.kick_scheduled_at);
			if (since >= std::chrono::seconds(entry.kick_notified ? 4 : 2))
			{
				due.emplace_back(pc, entry.kick_msg);
				entry.kick_notified = true;
				entry.kick_notified_at = now;
			}
		}
		// Kick outside the loop: the logout hook erases from g_players.
		for (auto& [pc, msg] : due)
			Kick(pc, msg);
	}

	// Write the character and tribe name to this player's row when either changed. Only for a row
	// that says the character lives here. On a failed write the cache is cleared so it is retried.
	void SyncName(PlayerEntry& entry, const std::string& sid, AShooterPlayerController* pc)
	{
		if (!g_worker || entry.last_name.empty())
			return;
		const std::string tribe = pc->GetPlayerCharacter() ? ToStd(pc->GetPlayerCharacter()->TribeNameField()) : std::string();
		if (entry.last_name == entry.written_name && tribe == entry.written_tribe)
			return;
		entry.written_name = entry.last_name;
		entry.written_tribe = tribe;
		g_worker->Post([sid, name = entry.last_name, tribe](Db& db)
		{
			if (db.Exec("UPDATE characters SET name='" + db.Esc(name) + "', tribe_name='" + db.Esc(tribe)
				+ "' WHERE steam_id='" + db.Esc(sid) + "' AND server_key='" + db.Esc(g_server_key) + "'") >= 0)
				return;
			Log::GetLog()->error("Name update failed for {}: {}", sid, db.LastError());
			g_game_queue.Post([sid]
			{
				auto it = g_players.find(sid);
				if (it != g_players.end())
					it->second.written_name.clear();
			});
		});
	}

	// Every 5 s: record characters that appeared through creation or a transfer download,
	// and retry record loads that failed.
	void Reconcile()
	{
		if (g_worker)
			CreateTables(*g_worker);
		RetryClaims();
		ForEachOnlinePlayer([](AShooterPlayerController* pc)
		{
			const std::string sid = IdOf(pc);
			if (sid.empty())
				return;
			auto it = g_players.find(sid);
			if (it == g_players.end())
				return;
			PlayerEntry& entry = it->second;

			if (pc->GetPlayerCharacter())
			{
				const std::string name = ToStd(ArkApi::IApiUtils::GetCharacterName(pc));
				if (!name.empty())
					entry.last_name = name;
			}

			if (!entry.loaded)
			{
				QueueRecordLoad(sid);
				return;
			}
			if (entry.kicked || g_this_excluded || !pc->GetPlayerCharacter())
				return;

			const bool home_here = entry.has_row && entry.row_server == g_server_key && !entry.row_in_transit;
			if (home_here)
			{
				SyncName(entry, sid, pc);
				return;
			}

			// Recorded elsewhere but joined with a character here = duplicate, handled at login.
			if (entry.has_row && entry.row_server != g_server_key && entry.had_data_at_login)
				return;

			// In transit but still standing here: the upload didn't happen (failed or cancelled).
			// Clear the flag quietly; this is not an arrival.
			if (entry.has_row && entry.row_server == g_server_key && entry.row_in_transit)
			{
				Claim(entry, sid, ArkApi::IApiUtils::GetPlayerID(pc), "upload did not complete");
				return;
			}

			// Character exists here now: created (allowed) or downloaded via obelisk.
			const bool arrival = entry.has_row;
			const std::string from = entry.row_server;
			Claim(entry, sid, ArkApi::IApiUtils::GetPlayerID(pc), arrival ? "transfer arrival" : "new character");
			if (arrival)
				g_discord.Post(Channel::Transfers, PlayerEvent("Transfer arrived", pc, sid, { "[From] " + from, "[To] " + g_server_key }));
			else
				g_discord.Post(Channel::Logins, PlayerEvent("New character created", pc, sid));
		});
	}

	// Every 60 s: refresh exclusions and kick any online player banned since they joined.
	void Sweep()
	{
		if (!g_worker)
			return;
		// The texts are copied: playerlogin.reload may replace them while this runs on the worker.
		g_worker->Post([msg = g_cfg.msg](Db& db)
		{
			auto excl = db.Query("SELECT 1 FROM exclusions WHERE server_key='" + db.Esc(g_server_key) + "'");
			auto bans = db.Query("SELECT steam_id, expires, reason, DATE_FORMAT(FROM_UNIXTIME(expires), '%Y-%m-%d %H:%i')"
				" FROM bans WHERE expires=0 OR expires>UNIX_TIMESTAMP()");
			if (!excl || !bans)
				return;

			const bool excluded = !excl->empty();
			std::unordered_map<std::string, std::string> active;
			for (const DbRow& b : *bans)
				active[Lower(b[0].value_or(""))] = BanMessage(msg, ToI64(b[1]), b[3].value_or(""), b[2].value_or(""));

			g_game_queue.Post([excluded, active]
			{
				g_this_excluded = excluded;
				if (active.empty())
					return;
				std::vector<std::pair<AShooterPlayerController*, std::string>> kicks;
				ForEachOnlinePlayer([&](AShooterPlayerController* pc)
				{
					auto it = active.find(IdOf(pc));
					if (it != active.end())
						kicks.emplace_back(pc, it->second);
				});
				for (auto& [pc, msg] : kicks)
				{
					auto it = g_players.find(IdOf(pc));
					if (it != g_players.end() && !it->second.kick_msg.empty())
						continue; // already being removed
					g_discord.Post(Channel::Moderation, PlayerEvent("Banned player kicked (ban sweep)", pc, IdOf(pc), { "[Message] " + msg }));
					ScheduleKick(IdOf(pc), pc, msg);
				}
			});
		});
	}

	// Every IntervalMinutes: remove this server's records whose character profile is gone.
	void Verify()
	{
		if (!g_worker)
			return;
		if (!g_cfg.verify.enabled)
		{
			Log::GetLog()->info("Verification: disabled in config");
			return;
		}
		if (g_this_excluded)
		{
			Log::GetLog()->info("Verification: skipped, this server is in the exclusions table");
			return;
		}

		std::unordered_set<std::string> online;
		ForEachOnlinePlayer([&](AShooterPlayerController* pc) { online.insert(IdOf(pc)); });

		const fs::path dir = g_profile_dir;
		const VerifyConfig vc = g_cfg.verify;

		g_worker->Post([online = std::move(online), dir, vc](Db& db)
		{
			// Safety: never act on a profile folder that doesn't look like a live save.
			std::error_code ec;
			bool has_profiles = false;
			if (fs::is_directory(dir, ec))
			{
				for (const auto& f : fs::directory_iterator(dir, ec))
				{
					if (f.path().extension() == ".arkprofile")
					{
						has_profiles = true;
						break;
					}
				}
			}
			if (!has_profiles)
			{
				Log::GetLog()->warn("Verification skipped: no .arkprofile files in {}", dir.string());
				return;
			}

			const std::string key = db.Esc(g_server_key);
			auto rows = db.Query("SELECT steam_id, player_id, last_seen FROM characters WHERE server_key='" + key
				+ "' AND in_transit=0 AND last_seen < UNIX_TIMESTAMP() - " + std::to_string(vc.grace_min * 60));
			if (!rows)
			{
				Log::GetLog()->error("Verification query failed: {}", db.LastError());
				return;
			}

			Log::GetLog()->info("Verification: {} record(s) on {} older than {} min to check against {}",
				rows->size(), g_server_key, vc.grace_min, dir.string());

			int removed = 0, candidates = 0;
			for (const DbRow& r : *rows)
			{
				const std::string sid = Lower(r[0].value_or(""));
				if (sid.empty() || online.count(sid))
					continue;
				if (fs::exists(dir / (sid + ".arkprofile"), ec))
					continue;

				++candidates;
				if (removed >= vc.max_removals_per_run)
					continue;

				const std::string last_seen = std::to_string(ToI64(r[2]));
				const std::string pid = r[1] ? *r[1] : "NULL";
				// Conditional delete: only if nothing touched the row since we read it.
				const long long n = db.Exec("DELETE FROM characters WHERE steam_id='" + db.Esc(sid) + "' AND server_key='" + key
					+ "' AND in_transit=0 AND last_seen=" + last_seen);
				if (n == 1)
				{
					++removed;
					db.Exec("INSERT INTO verification_log (steam_id, server_key, player_id, last_seen, removed_at, reason) VALUES ('"
						+ db.Esc(sid) + "','" + key + "'," + pid + "," + last_seen + ",UNIX_TIMESTAMP(),'no profile in save')");
					Log::GetLog()->warn("Verification removed {} (PlayerId {}) from {}: no profile in save", sid, pid, g_server_key);
					g_discord.Post(Channel::Duplicates, "[Event] Character record removed (no profile in save)\n[Server] " + g_server_key
						+ "\n[SteamID] " + sid + "\n[PlayerId] " + pid + "\n[Last Seen] " + FormatUnix(ToI64(r[2]))
						+ "\n[Timestamp] " + Stamp());
				}
			}

			if (candidates > removed)
				Log::GetLog()->warn("Verification: {} more missing profiles left for the next run (MaxRemovalsPerRun={})",
					candidates - removed, vc.max_removals_per_run);
			Log::GetLog()->info("Verification: done, {} removed", removed);
		});
	}
}

// ---------------------------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------------------------

DECLARE_HOOK(AShooterGameMode_HandleNewPlayer_Implementation, bool, AShooterGameMode*, AShooterPlayerController*, UPrimalPlayerData*, AShooterCharacter*, bool);
DECLARE_HOOK(AShooterGameMode_Logout, void, AShooterGameMode*, AController*);
// Aquatica PDB 1ea687d3-de66-46b6-9539-7c3a51eb5a46 age 1: the 184-byte config travels by
// value as a pointer to the caller's copy on MSVC x64. Reverify the signature on game updates.
DECLARE_HOOK(AShooterPlayerState_ServerRequestCreateNewPlayer_Implementation, void, AShooterPlayerState*, FPrimalPlayerCharacterConfigStructReplicated*);
DECLARE_HOOK(AShooterPlayerController_ServerUploadCurrentCharacterAndItems_Implementation, void, AShooterPlayerController*, UPrimalInventoryComponent*);

bool Hook_AShooterGameMode_HandleNewPlayer_Implementation(AShooterGameMode* _this, AShooterPlayerController* pc,
	UPrimalPlayerData* player_data, AShooterCharacter* character, bool is_from_login)
{
	// g_server_key is empty until the world is ready; anyone joining before that is picked up
	// by InitWorldDependent's sweep of online players.
	if (!(g_alive && is_from_login && pc && !g_server_key.empty()))
		return AShooterGameMode_HandleNewPlayer_Implementation_original(_this, pc, player_data, character, is_from_login);

	// After an error the player is let in, as when the database doesn't answer: the record is loaded in the background and
	// no character can be created until it is.
	std::string sid;
	bool load_later = false;
	const bool admitted = PluginGuards::Guarded("HandleNewPlayer", [&]
		{
			sid = IdOf(pc);
			if (sid.empty())
				return true;

			PlayerEntry& entry = g_players[sid];
			entry = PlayerEntry{};
			entry.had_data_at_login = player_data != nullptr;
			if (!player_data)
			{
				g_joined_without_character[sid] = std::time(nullptr);
				SaveArrivals();
			}

			std::string saved_name;
			if (player_data && player_data->MyDataField())
			{
				saved_name = ToStd(player_data->MyDataField()->MyPlayerCharacterConfigField().PlayerCharacterName);
				entry.data_player_id = player_data->MyDataField()->PlayerDataIDField();
			}
			entry.last_name = saved_name;

			// Decide before anything spawns: one primary-key lookup on the game thread (LAN, ~1 ms).
			// If the database doesn't answer, fall back to the background load after spawning.
			const LoginResult r = FetchRecord(CmdDb(), sid);

			// The Discord message must not decide who gets in.
			PluginGuards::Guarded("HandleNewPlayer (Discord)", [&]
			{
				if (!g_discord.Enabled(Channel::Logins))
					return;
				std::vector<std::string> join_lines{ std::string("[Character Here] ") + (entry.had_data_at_login ? "yes" : "no") };
				if (r.ok && r.has_row && r.in_transit && r.server != g_server_key)
					join_lines.push_back("[Arriving From] " + r.server + " (transfer)");
				g_discord.Post(Channel::Logins, PlayerEvent("Joined", pc, sid, join_lines, saved_name));
			}, [] {});
			if (!r.ok)
			{
				load_later = true;
				return true;
			}

			const Gate gate = ApplyRecord(sid, pc, g_players[sid], r, true);
			if (gate == Gate::Block)
			{
				// Banned, or a duplicate copy of a character recorded elsewhere: never spawn it.
				// Hold them on the character creation screen; ProcessKicks shows the reason and disconnects.
				// (Never the download screen: that's left to the game's own transfer flow.)
				Log::GetLog()->info("Spawn blocked for {} at login", sid);
				pc->ClientShowCharacterCreationUI(false);
				return false;
			}
			return true;
		}, [&] { load_later = !sid.empty(); return true; });
	if (!admitted)
		return false;
	if (load_later)
	{
		const bool result = AShooterGameMode_HandleNewPlayer_Implementation_original(_this, pc, player_data, character, is_from_login);
		PluginGuards::Guarded("HandleNewPlayer (loading later)", [&] { QueueRecordLoad(sid); }, [] {});
		return result;
	}

	// Normal game flow from here, including its own download screen during a transfer.
	// A player whose character lives elsewhere gets "last seen on X" shortly after joining,
	// and any attempt to create a character here is refused (creation hook).
	return AShooterGameMode_HandleNewPlayer_Implementation_original(_this, pc, player_data, character, is_from_login);
}

void Hook_AShooterGameMode_Logout(AShooterGameMode* _this, AController* exiting)
{
	PluginGuards::Guarded("Logout", [&]
		{
			if (g_alive && exiting)
			{
				const std::string sid = IdOf(exiting);
				// Whatever happens below, the player is gone.
				struct Forget { const std::string& id; ~Forget() { g_players.erase(id); } } forget{ sid };
				auto it = g_players.find(sid);
				if (it != g_players.end())
				{
					const PlayerEntry& entry = it->second;
					if (g_discord.Enabled(Channel::Logins))
						g_discord.Post(Channel::Logins, PlayerEvent("Left", static_cast<AShooterPlayerController*>(exiting), sid,
							{ "[Session] " + Duration(std::chrono::steady_clock::now() - entry.joined_at) }, entry.last_name));
					if (!g_this_excluded && entry.has_row && entry.row_server == g_server_key && g_worker)
					{
						// Touch last_seen so the verification grace window starts at logout.
						g_worker->Post([sid](Db& db)
						{
							db.Exec("UPDATE characters SET last_seen=UNIX_TIMESTAMP() WHERE steam_id='" + db.Esc(sid)
								+ "' AND server_key='" + db.Esc(g_server_key) + "'");
						});
					}
				}
			}
		}, [] {});
	AShooterGameMode_Logout_original(_this, exiting);
}

void Hook_AShooterPlayerState_ServerRequestCreateNewPlayer_Implementation(AShooterPlayerState* _this,
	FPrimalPlayerCharacterConfigStructReplicated* config)
{
	// After an error the character is not created: a second one could not be told from the first.
	const bool allowed = PluginGuards::Guarded("ServerRequestCreateNewPlayer", [&]
		{
			AShooterPlayerController* pc = (g_alive && _this) ? _this->GetShooterController() : nullptr;
			if (pc && !g_this_excluded)
			{
				const std::string sid = IdOf(pc);
				auto it = g_players.find(sid);

				if (it == g_players.end() || !it->second.loaded)
				{
					// false = back to character creation (true would open "Download ARK Survivor").
					pc->ClientShowCharacterCreationUI(false);
					// Notify after the screen change; sent with it, the message flashes and is gone.
					DelayedNotify(sid, g_cfg.msg.record_loading, 2);
					return false; // blocked until we know where their character is
				}

				const PlayerEntry& entry = it->second;
				if (entry.has_row && entry.row_server != g_server_key)
				{
					Log::GetLog()->info("Blocked character creation for {} (recorded on {})", sid, entry.row_server);
					g_discord.Post(Channel::Duplicates, PlayerEvent("Character creation blocked", pc, sid,
						{ "[Registered On] " + entry.row_server }));
					pc->ClientShowCharacterCreationUI(false); // back to character creation
					DelayedNotify(sid, Replace(g_cfg.msg.creation_blocked, "{server}", entry.row_server), 2);
					return false;
				}
			}
			return true;
		}, [] { return false; });
	if (!allowed)
		return;

	AShooterPlayerState_ServerRequestCreateNewPlayer_Implementation_original(_this, config);
	// The new character is recorded by Reconcile once its pawn exists.
}

void Hook_AShooterPlayerController_ServerUploadCurrentCharacterAndItems_Implementation(AShooterPlayerController* _this,
	UPrimalInventoryComponent* inventory)
{
	// A player waiting to be kicked (duplicate copy or ban) must not upload: uploading a duplicate
	// copy is exactly the dupe this plugin exists to stop. This is the one case where the hook blocks.
	const bool blocked = PluginGuards::Guarded("ServerUploadCurrentCharacterAndItems", [&]
		{
			if (g_alive && _this)
			{
				auto pending = g_players.find(IdOf(_this));
				if (pending != g_players.end() && pending->second.kicked)
				{
					Log::GetLog()->warn("Blocked upload from {} (pending kick)", pending->first);
					return true;
				}
			}
			return false;
		}, [] { return false; });
	if (blocked)
		return;

	// Build the Discord event before the upload runs: the upload removes the character from the
	// world, after which its name can no longer be read.
	std::string upload_event;
	std::string sid;
	TWeakObjectPtr<AShooterPlayerController> controller;
	PluginGuards::Guarded("ServerUploadCurrentCharacterAndItems (before)", [&]
		{
			if (!g_alive || !_this)
				return;
			sid = IdOf(_this);
			if (sid.empty())
				return;
			controller = GetWeakReference(_this);
			upload_event = PlayerEvent("Character uploaded", _this, sid, { "[From] " + g_server_key });
		}, [] {});

	AShooterPlayerController_ServerUploadCurrentCharacterAndItems_Implementation_original(_this, inventory);

	PluginGuards::Guarded("ServerUploadCurrentCharacterAndItems (after)", [&]
		{
			if (!g_alive || sid.empty())
				return;
			auto* player = controller.Get();
			if (!player)
				return;

			// This function runs more than once per obelisk transfer (e.g. an items pass before the
			// character itself). Only the call that actually took the character out of the world is the
			// upload; if the character is still here, nothing was uploaded.
			if (player->GetPlayerCharacter())
				return;

			g_discord.Post(Channel::Transfers, upload_event);

			if (g_this_excluded || !g_worker)
				return;

			auto it = g_players.find(sid);
			if (it == g_players.end() || !it->second.has_row || it->second.row_server != g_server_key)
				return;

			// Observer only: mark the record in transit so verification leaves it alone until the
			// character arrives somewhere. If the upload failed, the next login here clears the flag.
			it->second.row_in_transit = true;
			g_worker->Post([sid](Db& db)
			{
				db.Exec("UPDATE characters SET in_transit=1, last_seen=UNIX_TIMESTAMP() WHERE steam_id='" + db.Esc(sid)
					+ "' AND server_key='" + db.Esc(g_server_key) + "'");
				Log::GetLog()->info("{} uploaded from {} (in transit)", sid, g_server_key);
			});
		}, [] {});
}

// ---------------------------------------------------------------------------------------------
// Commands (RCON + admin console). Single-row statements on the game-thread connection.
// ---------------------------------------------------------------------------------------------

namespace
{
	std::vector<std::string> Split(const FString& body)
	{
		TArray<FString> parts;
		body.ParseIntoArray(parts, L" ", true);
		std::vector<std::string> out;
		for (const FString& p : parts)
			out.push_back(ToStd(p));
		return out;
	}


	std::string CmdBan(const std::vector<std::string>& a, const std::string& by)
	{
		if (a.size() < 4)
			return "Usage: playerlogin.ban <steamID> <hours, 0 = permanent> <reason>";
		const std::string sid = Lower(a[1]);
		if (!IsSteamId(sid))
			return "Invalid Steam ID: " + a[1];

		long long hours = 0;
		try { hours = std::stoll(a[2]); }
		catch (...) { return "Invalid hours: " + a[2]; }
		if (hours < 0)
			return "Hours must be 0 (permanent) or more";

		std::string reason;
		for (size_t i = 3; i < a.size(); ++i)
			reason += (i > 3 ? " " : "") + a[i];
		if (reason.size() > 255)
		{
			// Never cut inside a multi-byte character: the database refuses the half that is left.
			size_t end = 255;
			while (end > 0 && (static_cast<unsigned char>(reason[end]) & 0xC0) == 0x80)
				--end;
			reason.resize(end);
		}

		Db& db = CmdDb();
		const std::string expires = hours == 0 ? "0" : "UNIX_TIMESTAMP() + " + std::to_string(hours * 3600);
		const long long n = db.Exec("INSERT INTO bans (steam_id, expires, reason, banned_at, banned_by) VALUES ('" + sid + "',"
			+ expires + ",'" + db.Esc(reason) + "',UNIX_TIMESTAMP(),'" + db.Esc(by) + "')"
			" ON DUPLICATE KEY UPDATE expires=VALUES(expires), reason=VALUES(reason), banned_at=VALUES(banned_at), banned_by=VALUES(banned_by)");
		if (n < 0)
			return "Database error: " + db.LastError();

		// Kick right away if they're on this server; other servers pick it up within a minute.
		if (AShooterPlayerController* pc = FindById(sid))
		{
			std::string expires_text;
			if (hours > 0)
			{
				auto r = db.Query("SELECT DATE_FORMAT(FROM_UNIXTIME(expires), '%Y-%m-%d %H:%i') FROM bans WHERE steam_id='" + sid + "'");
				if (r && !r->empty())
					expires_text = (*r)[0][0].value_or("");
			}
			ScheduleKick(sid, pc, BanMessage(g_cfg.msg, hours == 0 ? 0 : 1, expires_text, reason));
		}

		Log::GetLog()->info("{} banned {} ({}): {}", by, sid, hours == 0 ? "permanent" : std::to_string(hours) + "h", reason);
		g_discord.Post(Channel::Moderation, "[Event] Ban\n[SteamID] " + sid + "\n[Length] "
			+ (hours == 0 ? std::string("permanent") : std::to_string(hours) + " hours") + "\n[Reason] " + reason
			+ "\n[By] " + by + " on " + g_server_key + "\n[Timestamp] " + Stamp());
		return hours == 0
			? "Banned " + sid + " permanently: " + reason
			: "Banned " + sid + " for " + std::to_string(hours) + " hours: " + reason;
	}

	std::string CmdUnban(const std::vector<std::string>& a, const std::string& by)
	{
		if (a.size() < 2)
			return "Usage: playerlogin.unban <steamID>";
		const std::string sid = Lower(a[1]);
		if (!IsSteamId(sid))
			return "Invalid Steam ID: " + a[1];

		Db& db = CmdDb();
		const long long n = db.Exec("DELETE FROM bans WHERE steam_id='" + sid + "'");
		if (n < 0)
			return "Database error: " + db.LastError();
		Log::GetLog()->info("{} unbanned {}", by, sid);
		if (n > 0)
			g_discord.Post(Channel::Moderation, "[Event] Unban\n[SteamID] " + sid + "\n[By] " + by + " on " + g_server_key
				+ "\n[Timestamp] " + Stamp());
		return n > 0 ? "Unbanned " + sid : "No ban found for " + sid;
	}

	std::string CmdLastSeen(const std::vector<std::string>& a)
	{
		if (a.size() < 2)
			return "Usage: playerlogin.LastSeen <steamID>";
		const std::string sid = Lower(a[1]);
		if (!IsSteamId(sid))
			return "Invalid Steam ID: " + a[1];

		Db& db = CmdDb();
		auto r = db.Query("SELECT server_key, in_transit, DATE_FORMAT(FROM_UNIXTIME(last_seen), '%Y-%m-%d %H:%i')"
			" FROM characters WHERE steam_id='" + sid + "'");
		if (!r)
			return "Database error: " + db.LastError();
		if (r->empty())
			return "No record for " + sid;

		const DbRow& x = (*r)[0];
		std::string out = sid + " was last seen on " + x[0].value_or("?") + " at " + x[2].value_or("?") + " UTC";
		if (ToI64(x[1]) != 0)
			out += " (character uploaded, in transit)";
		return out;
	}

	std::string CmdReset(const std::vector<std::string>& a, const std::string& by)
	{
		if (a.size() < 2)
			return "Usage: playerlogin.reset <steamID>";
		const std::string sid = Lower(a[1]);
		if (!IsSteamId(sid))
			return "Invalid Steam ID: " + a[1];

		Db& db = CmdDb();
		const long long n = db.Exec("DELETE FROM characters WHERE steam_id='" + sid + "'");
		if (n < 0)
			return "Database error: " + db.LastError();

		g_lost_claims.erase(sid);
		auto it = g_players.find(sid);
		if (it != g_players.end())
		{
			it->second.has_row = false;
			it->second.row_server.clear();
			it->second.row_in_transit = false;
		}
		Log::GetLog()->info("{} reset the character record for {}", by, sid);
		if (n > 0)
			g_discord.Post(Channel::Moderation, "[Event] Character record reset\n[SteamID] " + sid + "\n[By] " + by + " on "
				+ g_server_key + "\n[Timestamp] " + Stamp());
		return n > 0 ? "Reset " + sid + ": next server they log into with a character becomes their record"
			: "No record for " + sid;
	}

	std::string Dispatch(const FString& body, const std::string& by)
	{
		const auto args = Split(body);
		if (args.empty())
			return {};
		const std::string cmd = Lower(args[0]);
		try
		{
			if (cmd == "playerlogin.ban") return CmdBan(args, by);
			if (cmd == "playerlogin.unban") return CmdUnban(args, by);
			if (cmd == "playerlogin.lastseen") return CmdLastSeen(args);
			if (cmd == "playerlogin.reset") return CmdReset(args, by);
		}
		catch (const std::exception& e)
		{
			return std::string("Error: ") + e.what();
		}
		return {};
	}

	const wchar_t* kCommands[] = { L"playerlogin.ban", L"playerlogin.unban", L"playerlogin.LastSeen", L"playerlogin.reset" };

	void OnRcon(RCONClientConnection* conn, RCONPacket* packet, UWorld*)
	{
		FString reply = ToF(Dispatch(packet->Body, "rcon"));
		conn->SendMessageW(packet->Id, 0, &reply);
	}

	void OnConsole(APlayerController* player, FString* cmd, bool)
	{
		auto* pc = static_cast<AShooterPlayerController*>(player);
		if (!pc || !pc->bIsAdmin().Get())
			return;
		const std::string reply = Dispatch(*cmd, "admin:" + IdOf(pc));
		const FString msg = ToF(reply);
		ArkApi::GetApiUtils().SendServerMessage(pc, FLinearColor(0.4f, 1.0f, 0.4f, 1.0f), L"{}", *msg);
	}
}

// ---------------------------------------------------------------------------------------------
// Load / unload
// ---------------------------------------------------------------------------------------------

namespace
{
	// ASE's API looks hooks up by name only (no signature).
	const char* kHookCreate = "AShooterPlayerState.ServerRequestCreateNewPlayer_Implementation";
	const char* kHookLogin = "AShooterGameMode.HandleNewPlayer_Implementation";
	const char* kHookLogout = "AShooterGameMode.Logout";
	const char* kHookUpload = "AShooterPlayerController.ServerUploadCurrentCharacterAndItems_Implementation";

	// ProfileDirectory from the config, or found automatically. ASE keeps <SteamID>.arkprofile
	// directly in SavedArks (no per-map folder, unlike ASA); a SavedArks\<MapName> folder is used
	// instead only if it exists and holds profiles.
	fs::path ResolveProfileDir()
	{
		if (!g_cfg.verify.profile_dir.empty())
			return fs::path(g_cfg.verify.profile_dir).lexically_normal();

		const fs::path saved_arks = fs::path(ArkApi::Tools::GetCurrentDir()) / ".." / ".." / "Saved" / "SavedArks";
		const auto has_profiles = [](const fs::path& dir)
		{
			std::error_code ec;
			if (!fs::is_directory(dir, ec))
				return false;
			for (const auto& f : fs::directory_iterator(dir, ec))
				if (f.path().extension() == ".arkprofile")
					return true;
			return false;
		};
		const fs::path dir = has_profiles(saved_arks / MapName()) ? saved_arks / MapName() : saved_arks;
		return dir.lexically_normal();
	}

	// Server identity and profile folder need the world, which isn't ready during Plugin_Init
	// on a cold start. This runs once the world exists.
	void InitWorldDependent()
	{
		if (const std::string key = ServerKeyFromCommandLine(); !key.empty())
			g_server_key = key;
		else
			g_server_key = MapName();
		LoadArrivals();

		g_profile_dir = ResolveProfileDir();

		Log::GetLog()->info("PlayerLogin: this server is '{}', profiles in {}", g_server_key, g_profile_dir.string());

		Log::GetLog()->info("Verification: first run in {} min, then every {} min",
			g_cfg.verify.startup_delay_min, g_cfg.verify.interval_min);
		g_verify_next = std::chrono::steady_clock::now() + std::chrono::minutes(g_cfg.verify.startup_delay_min);

		// Players already online after a hot reload get their records loaded now.
		ForEachOnlinePlayer([](AShooterPlayerController* pc)
		{
			const std::string sid = IdOf(pc);
			if (sid.empty() || g_players.count(sid))
				return;
			PlayerEntry entry;
			entry.had_data_at_login = pc->GetPlayerCharacter() != nullptr;
			g_players[sid] = entry;
			QueueRecordLoad(sid);
		});
	}

	// Everything periodic, once per second on the game thread (AddOnTimerCallback).
	void Tick()
	{
		if (!g_alive)
			return;

		if (!g_world_ready)
		{
			// Server identity and profile folder need the world, which isn't ready during Plugin_Init.
			if (ArkApi::GetApiUtils().GetStatus() != ArkApi::ServerStatus::Ready || !ArkApi::GetApiUtils().GetWorld())
				return;
			g_world_ready = true;
			InitWorldDependent();
		}

		++g_tick;
		g_game_queue.Drain();
		ProcessKicks();
		RunDueTasks();
		if (g_tick % 2 == 0) g_discord.Flush();
		if (g_tick % 5 == 0) Reconcile();
		if (g_tick % 60 == 0) Sweep();

		const auto now = std::chrono::steady_clock::now();
		if (now >= g_verify_next)
		{
			g_verify_next = now + std::chrono::minutes(g_cfg.verify.interval_min);
			Verify();
		}
	}
}

namespace
{
	const wchar_t* kReloadCommand = L"playerlogin.reload";

	struct RuntimeRegistrations
	{
		std::array<PluginGuards::HookGuard, 4> hooks;
		std::vector<PluginGuards::Registration> commands;
		PluginGuards::Registration timer;
	};

	using ReloadRegistrations = std::array<PluginGuards::Registration, 2>;
	std::unique_ptr<ReloadRegistrations> g_reload_commands;
	std::unique_ptr<RuntimeRegistrations> g_runtime;

	void StopPlugin();

	void ApplyDiscordUrls()
	{
		g_discord.SetUrl(Channel::Logins, g_cfg.discord.logins);
		g_discord.SetUrl(Channel::Transfers, g_cfg.discord.transfers);
		g_discord.SetUrl(Channel::Duplicates, g_cfg.discord.duplicates);
		g_discord.SetUrl(Channel::Moderation, g_cfg.discord.moderation);
	}

	// Build the registrations locally so any failed step releases what was already installed.
	bool StartPlugin()
	{
		if (g_alive)
			return true;

		return PluginGuards::Guarded("PlayerLogin startup", []
		{
			ApplyDiscordUrls();
			auto worker = std::make_unique<DbWorker>(g_cfg.db);
			auto runtime = std::make_unique<RuntimeRegistrations>();
			runtime->hooks = {
				PluginGuards::HookGuard(kHookLogin, &Hook_AShooterGameMode_HandleNewPlayer_Implementation,
					&AShooterGameMode_HandleNewPlayer_Implementation_original),
				PluginGuards::HookGuard(kHookLogout, &Hook_AShooterGameMode_Logout, &AShooterGameMode_Logout_original),
				PluginGuards::HookGuard(kHookCreate, &Hook_AShooterPlayerState_ServerRequestCreateNewPlayer_Implementation,
					&AShooterPlayerState_ServerRequestCreateNewPlayer_Implementation_original),
				PluginGuards::HookGuard(kHookUpload, &Hook_AShooterPlayerController_ServerUploadCurrentCharacterAndItems_Implementation,
					&AShooterPlayerController_ServerUploadCurrentCharacterAndItems_Implementation_original)
			};

			for (const wchar_t* command : kCommands)
			{
				runtime->commands.push_back(PluginGuards::RconCommand(command, &OnRcon));
				runtime->commands.push_back(PluginGuards::ConsoleCommand(command, &OnConsole));
			}
			runtime->timer = PluginGuards::TimerCallback(L"PlayerLogin_Tick", &Tick);

			g_tables_done = false;
			g_tables_busy = false;
			g_tables_waiting = false;
			CreateTables(*worker);
			g_worker = std::move(worker);
			g_runtime = std::move(runtime);
			g_world_ready = false;
			g_tick = 0;
			g_alive = true;
			return true;
		}, []
		{
			StopPlugin();
			return false;
		});
	}

	bool SameDb(const DbConfig& a, const DbConfig& b)
	{
		return a.host == b.host && a.port == b.port && a.user == b.user && a.password == b.password
			&& a.database == b.database && a.ssl == b.ssl;
	}

	struct ReloadResult
	{
		bool ok;
		std::string text;
	};

	// Re-reads config.json. Messages, Discord webhooks and the verification rules apply at once.
	// Mysql, StartupDelayMinutes and IntervalMinutes keep their running values and are named in
	// the reply as needing a restart. A config.json that fails to parse changes nothing. If the
	// plugin didn't start because config.json was broken at boot, a successful reload starts it.
	ReloadResult Reload()
	{
		Config next;
		try
		{
			next = ReadConfig();
		}
		catch (const std::exception& e)
		{
			Log::GetLog()->error("Config reload failed: {}", e.what());
			return { false, std::string("PlayerLogin: reload failed - ") + e.what()
				+ (g_alive ? " (previous settings still active)" : "") };
		}

		if (!g_alive)
		{
			g_cfg = std::move(next);
			if (!StartPlugin())
				return { false, "PlayerLogin: plugin failed to start, see the server log" };
			Log::GetLog()->info("PlayerLogin: config loaded, plugin started");
			return { true, "PlayerLogin: config loaded, plugin started" };
		}

		std::vector<std::string> restart;
		if (!SameDb(next.db, g_cfg.db))
			restart.emplace_back("Mysql");
		if (next.verify.startup_delay_min != g_cfg.verify.startup_delay_min)
			restart.emplace_back("StartupDelayMinutes");
		if (next.verify.interval_min != g_cfg.verify.interval_min)
			restart.emplace_back("IntervalMinutes");

		const bool dir_changed = next.verify.profile_dir != g_cfg.verify.profile_dir;

		g_cfg.msg = next.msg;
		g_cfg.discord = next.discord;
		g_cfg.verify.enabled = next.verify.enabled;
		g_cfg.verify.grace_min = next.verify.grace_min;
		g_cfg.verify.stale_entry_days = next.verify.stale_entry_days;
		g_cfg.verify.max_removals_per_run = next.verify.max_removals_per_run;
		g_cfg.verify.profile_dir = next.verify.profile_dir;
		ApplyDiscordUrls();

		if (dir_changed && g_world_ready)
		{
			g_profile_dir = ResolveProfileDir();
			Log::GetLog()->info("PlayerLogin: profiles now read from {}", g_profile_dir.string());
		}

		std::string text = "PlayerLogin: config reloaded";
		if (!restart.empty())
		{
			text += ". Restart the server to apply:";
			for (size_t i = 0; i < restart.size(); ++i)
				text += (i ? ", " : " ") + restart[i];
		}
		Log::GetLog()->info("{}", text);
		return { true, text };
	}

	void OnReloadRcon(RCONClientConnection* conn, RCONPacket* packet, UWorld*)
	{
		FString reply = ToF(Reload().text);
		conn->SendMessageW(packet->Id, 0, &reply);
	}

	void OnReloadConsole(APlayerController* player, FString*, bool)
	{
		auto* pc = static_cast<AShooterPlayerController*>(player);
		if (!pc || !pc->bIsAdmin().Get())
			return;
		const ReloadResult r = Reload();
		const FString msg = ToF(r.text);
		ArkApi::GetApiUtils().SendServerMessage(pc,
			r.ok ? FLinearColor(0.4f, 1.0f, 0.4f, 1.0f) : FLinearColor(1.0f, 0.3f, 0.3f, 1.0f), L"{}", *msg);
	}
}

extern "C" __declspec(dllexport) void Plugin_Init()
{
	if (g_reload_commands)
		return;
	Log::Get().Init(PROJECT_NAME);

	PluginGuards::Guarded("PlayerLogin initialization", []
	{
		// Keep the reload commands available so an admin can fix a bad startup config.
		g_reload_commands = std::make_unique<ReloadRegistrations>(ReloadRegistrations{
			PluginGuards::RconCommand(kReloadCommand, &OnReloadRcon),
			PluginGuards::ConsoleCommand(kReloadCommand, &OnReloadConsole)
		});

		try
		{
			g_cfg = ReadConfig();
		}
		catch (const std::exception& e)
		{
			Log::GetLog()->critical("PlayerLogin: config error, plugin not started: {}", e.what());
			Log::GetLog()->critical("PlayerLogin: fix config.json and run playerlogin.reload");
			return;
		}
		StartPlugin();
	}, [] {});
}

namespace
{
	void StopPlugin()
	{
		g_alive = false;
		g_runtime.reset();
		g_delayed.clear();

		// Drain queued writes before closing the database and clearing game-thread work.
		g_worker.reset();
		g_cmd_db.reset();
		g_game_queue.Clear();
		g_discord.Clear();
		g_players.clear();
		g_lost_claims.clear();
		g_joined_without_character.clear();
		g_server_key.clear();
	}
}

extern "C" __declspec(dllexport) void Plugin_Unload()
{
	g_reload_commands.reset();
	StopPlugin();
}
