#ifndef __CMySQL_H__
#define __CMySQL_H__
#include "IDataBase.h"
#include <mutex>
#include <cstdint>
#include <optional>
struct MYSQL;

namespace db
{
	class CMySQL : public IDataBase
	{
	public:
		CMySQL();
		~CMySQL();

	public:
		int Connect(const db::CConnectParam& param) override;
		int Close() override;
		bool PrepareForCheckout();

		int ExecUpdate(const std::string& strSQL) override;
		int ExecScript(const std::string& strSQL) override;
		const CTable& ExecQuery(const std::string& strSQL) override;

		bool BeginTransaction() override;
		bool EndTransaction() override;
		bool RollBackTransaction() override;

	private:
		bool IsValid();
		void DisConnect();
		int Open(const CConnectParam& param);

	private:
		std::mutex m_db_mutex;
		MYSQL* m_db{ nullptr };
		std::uint64_t m_keep_alive{ 0 };
		std::optional<CConnectParam> m_param;
	};
} // namespace db
#endif
