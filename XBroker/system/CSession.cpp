#include "../timer/CTimerManager.h"
#include "../log/CLogger.h"
#include "CSession.h"
#include "../request/RequestCenter.h"
#include "../network/CTcpClient.h"
#include "../network/common_net.h"
#include <algorithm>
#include <iostream>
#include <utility>

CSession::CSession(const CLoginInfo& info)
{
	m_auth = info;
}

CSession::~CSession()
{
	Stop();
}

bool CSession::Start()
{
	{
		std::lock_guard<std::mutex> lock(m_auth_mutex);
		bool bCredentialsValid = (m_auth.has_value() && m_auth->Valid()) || (m_login.has_value() && m_login->Valid());
		if (!bCredentialsValid)
		{
			return false;
		}
	}
	if (m_thread_conn.joinable() || 0 != m_heartbeat_timer)
	{
		return true;
	}
	m_stopping.store(false);
	m_thread_conn = std::thread(&CSession::ConnectionLoop, this);
	m_next_heartbeat = {};
	m_heartbeat_timer = timer::CTimerManager::Instance().Repeat("session heartbeat", std::chrono::milliseconds(250), [this](std::stop_token, timer::_TyTime)
	{
		MaintenanceLoop();
	});
	return true;
}

void CSession::Stop()
{
	if (!m_thread_conn.joinable() && 0 == m_heartbeat_timer)
	{
		return;
	}
	{
		std::lock_guard guard(m_loops_mutex);
		m_stopping.store(true);
	}
	NotifyState(SessionState::Stopping, "HQMarket session is stopping");
	m_loop_condition.notify_all();
	{
		std::lock_guard<std::mutex> lock(m_client_mutex);
		if (nullptr != m_client)
		{
			m_client->ShutDown();
		}
	}
	timer::CTimerManager::Instance().CancelAndWait(m_heartbeat_timer);
	m_heartbeat_timer = 0;
	if (m_thread_conn.joinable())
	{
		m_thread_conn.join();
	}
	{
		decltype(m_client) pClient;
		{
			std::lock_guard<std::mutex> lock(m_client_mutex);
			pClient = std::move(m_client);
		}
		if (nullptr != pClient)
		{
			pClient->Release();
		}
	}
	NotifyState(SessionState::Disconnected, "HQMarket session stopped");
}

void CSession::ClearHandlers()
{
	std::lock_guard<std::mutex> lock(m_handlers_mutex);
	m_handlers.clear();
	m_state_handlers.clear();
}

bool CSession::SendRequest(const CRequest& request)
{
	_TyRequest t = request.GetType();
	bool bAuthRequest = (_TyRequest::AUTH_LOGIN == t) || (_TyRequest::AUTH_REGISTER == t);
	if (!bAuthRequest && !IsAuthenticated())
	{
		return false;
	}
	std::lock_guard<std::mutex> lock(m_client_mutex);
	return (nullptr != m_client) && m_client->SendRequest(request);
}

void CSession::RegisterHandler(_TyRequestNotify&& handler)
{
	std::lock_guard<std::mutex> lock(m_handlers_mutex);
	m_handlers.emplace_back(std::move(handler));
}

void CSession::SetStateHandler(_TyStateHandler&& handler)
{
	std::lock_guard<std::mutex> lock(m_handlers_mutex);
	m_state_handlers.clear();
	if (nullptr != handler)
	{
		m_state_handlers.emplace_back(std::move(handler));
	}
}

void CSession::RegisterStateHandler(_TyStateHandler&& handler)
{
	if (nullptr == handler)
	{
		return;
	}
	std::lock_guard<std::mutex> lock(m_handlers_mutex);
	m_state_handlers.emplace_back(std::move(handler));
}

SessionState CSession::GetState() const
{
	return m_state.load();
}

bool CSession::IsConnected() const
{
	SessionState state = m_state.load();
	return (SessionState::Connected == state) || (SessionState::Authenticating == state) || (SessionState::Ready == state);
}

bool CSession::IsAuthenticated() const
{
	return SessionState::Ready == m_state.load();
}

void CSession::ConnectionLoop()
{
	int nReConnectSeconds = 1;
	while (!m_stopping.load())
	{
		NotifyState(1 == nReConnectSeconds ? SessionState::Connecting : SessionState::Reconnecting, 1 == nReConnectSeconds ? "Connecting to HQMarket" : "Reconnecting to HQMarket in " + std::to_string(nReConnectSeconds) + " seconds");
		std::optional<CLoginInfo> info;
		{
			std::lock_guard<std::mutex> lock(m_auth_mutex);
			info = m_auth.has_value() ? m_auth : m_login;
		}
		if (!info.has_value() || !info->Valid())
		{
			NotifyState(SessionState::Disconnected, "HQMarket login information is invalid");
			break;
		}
		decltype(m_client) pClient = std::make_unique<net::CTcpClient>(info->m_host.m_host, static_cast<int>(info->m_host.m_port), info->m_ordered);
		pClient->RegisterHandler(std::bind_front(&CSession::OnClientNetEvent, this));
		int nRet = pClient->Initialize();
		if (0 == nRet)
		{
			{
				std::lock_guard<std::mutex> lock(m_client_mutex);
				m_client = std::move(pClient);
			}
			m_client->Start(true);
		}
		else
		{
			CLogger::Write(Level::Error, "system", "HQMarket connection initialization failed: ", nRet);
		}
		bool bAuthed = IsAuthenticated();
		decltype(m_client) pClosedClient;
		{
			std::lock_guard<std::mutex> lock(m_client_mutex);
			pClosedClient = std::move(m_client);
		}
		if (nullptr != pClosedClient)
		{
			pClosedClient->Release();
		}
		if (m_stopping.load())
		{
			break;
		}
		NotifyState(SessionState::Disconnected, "HQMarket connection closed");
		timer::CTimerSignal delay(m_loops_mutex, m_loop_condition, std::chrono::seconds(nReConnectSeconds), false);
		std::unique_lock<std::mutex> lock(m_loops_mutex);
		m_loop_condition.wait(lock, [this, &delay]()
		{
			return delay.Ready() || m_stopping.load();
		});
		std::function<void()> due = delay.Take();
		lock.unlock();
		if (nullptr != due)
		{
			due();
		}
		nReConnectSeconds = bAuthed ? 1 : (std::min)(m_max_reconnect_seconds, nReConnectSeconds * 2);
	}
}

void CSession::MaintenanceLoop()
{
	std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now();
	if (!m_stopping.load() && IsAuthenticated() && m_next_heartbeat <= now)
	{
		SendRequest(request::HeartBeat());
		m_next_heartbeat = now + std::chrono::seconds(m_heartbeat_seconds);
	}
}
int CSession::OnClientNetEvent(const net::CNetEvent& ev)
{
	if (net::em_event::connected == ev.m_event)
	{
		NotifyState(SessionState::Connected, "Connected to HQMarket");
		SendAuthentication();
		return 1;
	}
	if ((net::em_event::request == ev.m_event) && (nullptr != ev.m_request))
	{
		HandleResponse(*ev.m_request);
		return 1;
	}
	if ((net::em_event::disconnected == ev.m_event) || (net::em_event::error == ev.m_event) || (net::em_event::timeout == ev.m_event))
	{
		NotifyState(SessionState::Disconnected, "HQMarket connection lost");
		return 1;
	}
	return 0;
}

bool CSession::HandleAuthRequest(const CRequest& req)
{
	if (req.GetErrorInfo().has_value())
	{
		bool bRetryWithCredentials = false;
		{
			std::lock_guard<std::mutex> lock(m_auth_mutex);
			if (m_login.has_value() && !m_login->m_token.empty())
			{
				m_login->m_token.clear();
				bRetryWithCredentials = !m_login->m_user.empty() && !m_login->m_password.empty();
			}
		}
		if (bRetryWithCredentials)
		{
			SendAuthentication();
			return false;
		}
		std::optional<std::pair<int, std::string>> errorInfo = req.GetErrorInfo();
		NotifyState(SessionState::Connected, "HQMarket authentication failed: " + (errorInfo.has_value() ? errorInfo->second : req.GetExtraData("reason")));
		return false;
	}
	{
		std::lock_guard<std::mutex> lock(m_auth_mutex);
		if (m_auth.has_value())
		{
			m_auth->m_token = req.GetExtraData("token");
			m_login = std::move(m_auth);
			m_auth.reset();
		}
		else if (m_login.has_value() && !req.GetExtraData("token").empty())
		{
			m_login->m_token = req.GetExtraData("token");
		}
	}
	m_state.store(SessionState::Ready);
	{
		std::lock_guard<std::mutex> lock(m_client_mutex);
		if (nullptr != m_client)
		{
			m_client->SetReadTimeout(20);
		}
	}
	NotifyState(SessionState::Ready, "HQMarket session ready");
	return true;
}

void CSession::HandleResponse(const CRequest& req)
{
	if (request::IsAuthRequest(req))
	{
		HandleAuthRequest(req);
	}
	else
	{
		Dispatch(req);
	}
}

bool CSession::SendAuthentication()
{
	std::optional<CLoginInfo> info;
	{
		std::lock_guard<std::mutex> lock(m_auth_mutex);
		info = m_auth.has_value() ? m_auth : m_login;
	}
	if (!info.has_value() || !info->Valid())
	{
		NotifyState(SessionState::Connected, "HQMarket credentials are invalid");
		return false;
	}
	NotifyState(SessionState::Authenticating, "Authenticating with HQMarket");
	if (!info->m_token.empty())
	{
		return SendRequest(request::Auth(info->m_token));
	}
	return SendRequest(request::Auth(info->m_user, info->m_password));
}

void CSession::NotifyState(SessionState state, const std::string& strMessage)
{
	m_state.store(state);
	std::vector<_TyStateHandler> handlers;
	{
		std::lock_guard<std::mutex> lock(m_handlers_mutex);
		handlers = m_state_handlers;
	}
	for (const auto& handler : handlers)
	{
		if (nullptr != handler)
		{
			handler(state, strMessage);
		}
	}
}

void CSession::Dispatch(const CRequest& req)
{
	std::vector<_TyRequestNotify> handlers;
	{
		std::lock_guard<std::mutex> lock(m_handlers_mutex);
		handlers = m_handlers;
	}
	for (const auto& handler : handlers)
	{
		if (nullptr != handler)
		{
			handler(req);
		}
	}
}
