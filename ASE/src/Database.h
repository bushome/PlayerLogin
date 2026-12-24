#pragma once
// Thin MariaDB Connector/C wrapper plus a single background worker thread.
// Synchronous game-thread operations use their own connection.

#include "MysqlGuards.h"
#include "PluginGuards.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace PlayerLogin
{
	struct DbConfig
	{
		std::string host = "127.0.0.1";
		unsigned int port = 3306;
		std::string user;
		std::string password;
		std::string database;
		bool ssl = false; // false: plain connection (local / LAN MariaDB without TLS)
	};

	using DbRow = std::vector<std::optional<std::string>>;

	class Db
	{
	public:
		// pause: after a connection attempt that had to time out, fail at once for this long instead of waiting
		// again. For the game thread. A server that refuses at once is tried again every time.
		explicit Db(DbConfig cfg, std::chrono::seconds pause = {}) : cfg_(std::move(cfg)), pause_(pause) {}

		Db(const Db&) = delete;
		Db& operator=(const Db&) = delete;

		const std::string& LastError() const { return last_error_; }

		bool Connect()
		{
			conn_.reset();
			const auto started = std::chrono::steady_clock::now();
			if (started < paused_until_)
				return false; // last_error_ still says why
			PluginGuards::UniqueMysql connection(mysql_init(nullptr));
			if (!connection)
			{
				last_error_ = "mysql_init failed";
				return false;
			}

			unsigned int timeout = 5;
			mysql_options(connection.get(), MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
			mysql_options(connection.get(), MYSQL_OPT_READ_TIMEOUT, &timeout);
			mysql_options(connection.get(), MYSQL_OPT_WRITE_TIMEOUT, &timeout);
			mysql_options(connection.get(), MYSQL_SET_CHARSET_NAME, "utf8mb4");

			// Connector/C 3.4+ requires TLS and verifies the server certificate by default, which fails
			// against a MariaDB server without TLS ("SSL is required, but the server does not support it").
			// Ssl=false: never use TLS. Ssl=true: require TLS but accept a self-signed server certificate.
			my_bool enforce = cfg_.ssl ? 1 : 0;
			my_bool verify = 0;
			mysql_optionsv(connection.get(), MYSQL_OPT_SSL_ENFORCE, &enforce);
			mysql_optionsv(connection.get(), MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verify);

			if (!mysql_real_connect(connection.get(), cfg_.host.c_str(), cfg_.user.c_str(), cfg_.password.c_str(),
				cfg_.database.c_str(), cfg_.port, nullptr, 0))
			{
				last_error_ = mysql_error(connection.get());
				if (const auto now = std::chrono::steady_clock::now(); now - started >= std::chrono::seconds(1))
					paused_until_ = now + pause_;
				return false;
			}
			// All formatted timestamps are UTC, on every (re)connect.
			mysql_query(connection.get(), "SET time_zone='+00:00'");
			conn_ = std::move(connection);
			return true;
		}

		// A value that couldn't be escaped fails the statement it is for. Otherwise a connection that comes back in
		// between would run it with an empty value, e.g. record a player on a server without a name.
		std::string Esc(const std::string& in)
		{
			if (escape_failed_ || (!conn_ && !Connect()))
			{
				escape_failed_ = true;
				return {};
			}
			std::string out(in.size() * 2 + 1, '\0');
			const unsigned long n = mysql_real_escape_string(conn_.get(), out.data(), in.c_str(),
				static_cast<unsigned long>(in.size()));
			out.resize(n);
			return out;
		}

		// After a failed statement: false = no connection, so trying again can help. True = the server refused it.
		bool Connected() const { return conn_ != nullptr; }

		// Statement without a result set. Returns affected rows, or -1 on error.
		long long Exec(const std::string& sql)
		{
			if (!Run(sql))
				return -1;
			// Drain any unexpected result set.
			const PluginGuards::UniqueMysqlResult result(mysql_store_result(conn_.get()));
			return static_cast<long long>(mysql_affected_rows(conn_.get()));
		}

		// Statement with a result set. Returns nullopt on error.
		std::optional<std::vector<DbRow>> Query(const std::string& sql)
		{
			if (!Run(sql))
				return std::nullopt;

			const PluginGuards::UniqueMysqlResult res(mysql_store_result(conn_.get()));
			std::vector<DbRow> rows;
			if (!res)
			{
				if (mysql_field_count(conn_.get()) == 0)
					return rows;
				last_error_ = mysql_error(conn_.get());
				return std::nullopt;
			}

			const unsigned int cols = mysql_num_fields(res.get());
			while (MYSQL_ROW r = mysql_fetch_row(res.get()))
			{
				unsigned long* lens = mysql_fetch_lengths(res.get());
				DbRow row;
				row.reserve(cols);
				for (unsigned int i = 0; i < cols; ++i)
				{
					if (r[i])
						row.emplace_back(std::string(r[i], lens[i]));
					else
						row.emplace_back(std::nullopt);
				}
				rows.push_back(std::move(row));
			}
			return rows;
		}

	private:
		// Runs a statement, reconnecting once if the server went away.
		bool Run(const std::string& sql)
		{
			if (std::exchange(escape_failed_, false))
				return false;
			for (int attempt = 0; attempt < 2; ++attempt)
			{
				if (!conn_ && !Connect())
					return false;

				if (mysql_real_query(conn_.get(), sql.c_str(), static_cast<unsigned long>(sql.size())) == 0)
					return true;

				const unsigned int err = mysql_errno(conn_.get());
				last_error_ = mysql_error(conn_.get());
				// 2006 = server gone away, 2013 = lost connection, 4031 = idle timeout disconnect
				if (err == 2006 || err == 2013 || err == 4031)
				{
					conn_.reset();
					continue;
				}
				return false;
			}
			return false;
		}

		DbConfig cfg_;
		PluginGuards::UniqueMysql conn_;
		std::string last_error_;
		bool escape_failed_ = false;
		std::chrono::seconds pause_;
		std::chrono::steady_clock::time_point paused_until_{};
	};

	// Single background thread that owns the connection and runs jobs in order.
	// Ordering matters: a logout write queued after a login write must land after it.
	class DbWorker
	{
	public:
		using Job = std::function<void(Db&)>;

		explicit DbWorker(DbConfig cfg)
			: thread_(PluginGuards::StartThread("PlayerLogin database worker",
				[this, cfg = std::move(cfg)](std::stop_token stop) mutable
				{
					Loop(stop, std::move(cfg));
				}))
		{
		}

		void Post(Job job)
		{
			{
				std::lock_guard lock(mutex_);
				jobs_.push_back(std::move(job));
			}
			cv_.notify_one();
		}

	private:
		void Loop(std::stop_token stop, DbConfig cfg)
		{
			const PluginGuards::MysqlThreadScope mysql_thread;
			Db db(std::move(cfg));
			for (;;)
			{
				Job job;
				{
					std::unique_lock lock(mutex_);
					if (!cv_.wait(lock, stop, [this] { return !jobs_.empty(); }))
						return; // Stop requested and queue drained.
					job = std::move(jobs_.front());
					jobs_.pop_front();
				}
				PluginGuards::Guarded("PlayerLogin database job", [&] { job(db); }, [] {});
			}
		}

		std::mutex mutex_;
		std::condition_variable_any cv_;
		std::deque<Job> jobs_;
		std::jthread thread_; // Joined before destroying the queue and its synchronization objects.
	};

	// Results going back to the game thread. Drained by a game-thread timer.
	class GameQueue
	{
	public:
		void Post(std::function<void()> fn)
		{
			std::lock_guard lock(mutex_);
			items_.push_back(std::move(fn));
		}

		void Drain()
		{
			std::vector<std::function<void()>> local;
			{
				std::lock_guard lock(mutex_);
				local.swap(items_);
			}
			for (auto& fn : local)
				PluginGuards::Guarded("PlayerLogin database reply", fn, [] {});
		}

		void Clear()
		{
			std::lock_guard lock(mutex_);
			items_.clear();
		}

	private:
		std::mutex mutex_;
		std::vector<std::function<void()>> items_;
	};
}
