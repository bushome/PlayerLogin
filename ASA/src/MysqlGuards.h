// MysqlGuards.h - RAII owners for MariaDB Connector/C (libmariadb) handles.
//
// Companion to PluginGuards.h for plugins that link libmariadb. Implements the database rules
// of the plugin standard: one owner per connection, result and statement; one connection per
// thread; mysql_thread_init / mysql_thread_end on worker threads; TLS enforcement off (servers
// without TLS fail otherwise) and connect / read timeouts on every connection.

#pragma once

#include <mysql/mysql.h> // vcpkg libmariadb installs headers under include/mysql

#include <memory>
#include <stdexcept>
#include <string>

namespace PluginGuards
{
	struct MysqlCloser
	{
		void operator()(MYSQL* connection) const noexcept { mysql_close(connection); }
	};

	struct MysqlResultFreer
	{
		void operator()(MYSQL_RES* result) const noexcept { mysql_free_result(result); }
	};

	struct MysqlStatementCloser
	{
		void operator()(MYSQL_STMT* statement) const noexcept { mysql_stmt_close(statement); }
	};

	using UniqueMysql = std::unique_ptr<MYSQL, MysqlCloser>;
	using UniqueMysqlResult = std::unique_ptr<MYSQL_RES, MysqlResultFreer>;
	using UniqueMysqlStatement = std::unique_ptr<MYSQL_STMT, MysqlStatementCloser>;

	// Put one at the top of every thread function that uses MariaDB, before its connection is
	// opened, so it is destroyed after the connection is closed.
	class MysqlThreadScope
	{
	public:
		MysqlThreadScope()
		{
			if (mysql_thread_init() != 0)
				throw std::runtime_error("mysql_thread_init failed");
		}

		MysqlThreadScope(const MysqlThreadScope&) = delete;
		MysqlThreadScope& operator=(const MysqlThreadScope&) = delete;

		~MysqlThreadScope() { mysql_thread_end(); }
	};

	struct MysqlSettings
	{
		std::string host;
		std::string user;
		std::string password;
		std::string database;
		unsigned int port = 3306;
		unsigned int connect_timeout_seconds = 5;
		unsigned int read_timeout_seconds = 10;
	};

	// Opens a connection with the standard's options. Throws std::runtime_error with MariaDB's
	// message if it fails; the half-made connection is closed by its owner on the way out.
	[[nodiscard]] inline UniqueMysql Connect(const MysqlSettings& settings)
	{
		UniqueMysql connection(mysql_init(nullptr));
		if (!connection)
			throw std::runtime_error("mysql_init failed (out of memory)");

		my_bool off = 0;
		mysql_optionsv(connection.get(), MYSQL_OPT_SSL_ENFORCE, &off);
		mysql_optionsv(connection.get(), MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &off);
		unsigned int connect_timeout = settings.connect_timeout_seconds;
		unsigned int read_timeout = settings.read_timeout_seconds;
		mysql_optionsv(connection.get(), MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout);
		mysql_optionsv(connection.get(), MYSQL_OPT_READ_TIMEOUT, &read_timeout);

		if (mysql_real_connect(connection.get(), settings.host.c_str(), settings.user.c_str(),
			settings.password.c_str(), settings.database.c_str(), settings.port, nullptr, 0) == nullptr)
		{
			throw std::runtime_error(std::string("MariaDB connect failed: ") + mysql_error(connection.get()));
		}
		return connection;
	}

	// Runs a query and takes ownership of its result set. Returns an empty owner for statements
	// without a result set (INSERT, UPDATE, ...). Throws on error.
	[[nodiscard]] inline UniqueMysqlResult Query(MYSQL* connection, const std::string& sql)
	{
		if (mysql_real_query(connection, sql.c_str(), static_cast<unsigned long>(sql.size())) != 0)
			throw std::runtime_error(std::string("MariaDB query failed: ") + mysql_error(connection));
		UniqueMysqlResult result(mysql_store_result(connection));
		if (!result && mysql_field_count(connection) != 0)
			throw std::runtime_error(std::string("MariaDB store_result failed: ") + mysql_error(connection));
		return result;
	}
}
