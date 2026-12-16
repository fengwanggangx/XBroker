#include "../CODBC.h"
#include "../IDataBase.h"
#include <chrono>
#include <cstdlib>
#include <stdexcept>
#include <thread>

namespace
{
	void Check(bool success, const char* message)
	{
		if (!success)
		{
			throw std::runtime_error(message);
		}
	}

	std::string Session(db::IDataBase& connection)
	{
		const db::CTable& table = connection.ExecQuery("SELECT CONNECTION_ID(), DATABASE()");
		Check(1 == table.m_rows.size(), "Missing MySQL session");
		const db::_TyRow& row = table.m_rows.front();
		Check(db::to_string(row.at(1)) == std::getenv("XBROKER_TEST_MYSQL_DATABASE"), "Wrong database");
		return db::to_string(row.at(0));
	}
} // namespace

int main()
{
	const char* host = std::getenv("XBROKER_TEST_MYSQL_HOST");
	const char* database = std::getenv("XBROKER_TEST_MYSQL_DATABASE");
	const char* user = std::getenv("XBROKER_TEST_MYSQL_USER");
	const char* password = std::getenv("XBROKER_TEST_MYSQL_PASSWORD");
	const char* port = std::getenv("XBROKER_TEST_MYSQL_PORT");
	if ((nullptr == host) || (nullptr == database) || (nullptr == user) || (nullptr == password))
	{
		return 77;
	}
	db::CConnectParam param(host, nullptr == port ? 3306U : static_cast<unsigned int>(std::stoul(port)), user, password, database, "utf8mb4");
	db::CODBC pool;
	db::em_database type = db::em_database::mysql;
	Check(0 == pool.Connect(type, param, 1), "Cannot open pool");
	db::_TyDBPtr connection = pool.GetADataBase(type);
	Check(nullptr != connection, "First checkout failed");
	std::string first = Session(*connection);
	connection.reset();
	connection = pool.GetADataBase(type);
	Check((nullptr != connection) && (first == Session(*connection)), "Healthy session replaced");
	Check(0 == connection->ExecUpdate("SET SESSION wait_timeout=1"), "Cannot set idle timeout");
	connection.reset();
	std::this_thread::sleep_for(std::chrono::seconds(2));
	connection = pool.GetADataBase(type);
	Check((nullptr != connection) && (first != Session(*connection)), "Expired session not replaced");
	Check(0 == connection->ExecUpdate("SET SESSION wait_timeout=1"), "Cannot set transaction timeout");
	Check(connection->BeginTransaction(), "Cannot begin transaction");
	std::this_thread::sleep_for(std::chrono::seconds(2));
	Check(!connection->EndTransaction(), "Lost transaction reported as committed");
	Check(connection->ExecQuery("SELECT 1").m_columns.empty(), "Session replaced during lease");
	connection.reset();
	connection = pool.GetADataBase(type);
	Check((nullptr != connection) && !Session(*connection).empty(), "Cannot recover after lost transaction");
}
