//=============================================================================//
//
// Purpose: blocking HTTPS POST for client_s30 (WinHTTP, system TLS).
//
//=============================================================================//
#include <windows.h>
#include <winhttp.h>
#include <cstring>
#include <string>
#include "http.h"

static const size_t kMaxResponseBytes = 4u << 20;

struct HttpUrl_t
{
	std::wstring host;
	INTERNET_PORT nPort = INTERNET_DEFAULT_HTTPS_PORT;
	bool bTls = true;
};

static bool Http_ParseBase(const char* pszUrlBase, HttpUrl_t& out)
{
	if (!pszUrlBase)
		return false;
	std::string s = pszUrlBase;
	if (!_strnicmp(s.c_str(), "https://", 8))
		s.erase(0, 8);
	else if (!_strnicmp(s.c_str(), "http://", 7))
	{
		s.erase(0, 7);
		out.bTls = false;
		out.nPort = INTERNET_DEFAULT_HTTP_PORT;
	}
	const size_t nSlash = s.find('/');
	if (nSlash != std::string::npos)
		s.erase(nSlash);
	const size_t nColon = s.rfind(':');
	if (nColon != std::string::npos && s.find(']') == std::string::npos)
	{
		const int nPort = atoi(s.c_str() + nColon + 1);
		if (nPort <= 0 || nPort > 65535)
			return false;
		out.nPort = static_cast<INTERNET_PORT>(nPort);
		s.erase(nColon);
	}
	if (s.empty() || s.size() > 255)
		return false;
	for (const char c : s)
	{
		const bool bOk = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-';
		if (!bOk)
			return false;
	}
	out.host.assign(s.begin(), s.end());
	return true;
}

std::string S30Http_HostOf(const char* pszUrlBase)
{
	HttpUrl_t url;
	if (!Http_ParseBase(pszUrlBase, url))
		return std::string();
	std::string host;
	for (const wchar_t c : url.host)
		host.push_back(static_cast<char>(c)); // validated ASCII
	return host;
}

static std::string Http_LastError(const char* pszWhat)
{
	char sz[96];
	snprintf(sz, sizeof(sz), "%s failed (%lu)", pszWhat, GetLastError());
	return sz;
}

bool S30Http_PostJson(const char* pszUrlBase, bool bAllowPlain, const char* pszPath, const std::string& body,
	S30HttpResult_t& out, int nTimeoutMs)
{
	out = S30HttpResult_t();
	HttpUrl_t url;
	if (!Http_ParseBase(pszUrlBase, url))
	{
		out.error = "invalid host";
		return false;
	}
	if (!url.bTls && !bAllowPlain)
	{
		out.error = "plain HTTP refused";
		return false;
	}

	HINTERNET hSession = WinHttpOpen(L"R5F HTTPS/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
	if (!hSession)
	{
		out.error = Http_LastError("WinHttpOpen");
		return false;
	}
	DWORD nProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
	if (!WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &nProtocols, sizeof(nProtocols)))
	{
		// Older systems reject the TLS 1.3 bit.
		nProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
		WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &nProtocols, sizeof(nProtocols));
	}
	WinHttpSetTimeouts(hSession, nTimeoutMs, nTimeoutMs, nTimeoutMs, nTimeoutMs);

	bool bOk = false;
	HINTERNET hConnect = WinHttpConnect(hSession, url.host.c_str(), url.nPort, 0);
	HINTERNET hRequest = nullptr;
	if (!hConnect)
		out.error = Http_LastError("connect");
	else
	{
		std::wstring path;
		for (const char* p = pszPath; p && *p; ++p)
			path.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
		hRequest = WinHttpOpenRequest(hConnect, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER,
			WINHTTP_DEFAULT_ACCEPT_TYPES, url.bTls ? WINHTTP_FLAG_SECURE : 0);
		if (!hRequest)
			out.error = Http_LastError("request");
	}
	if (hRequest)
	{
		// The master server never redirects; a redirect is not followed off its host.
		DWORD nRedirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
		WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &nRedirect, sizeof(nRedirect));
		static const wchar_t s_wszHeaders[] = L"Content-Type: application/json\r\n";
		if (!WinHttpSendRequest(hRequest, s_wszHeaders, static_cast<DWORD>(-1L), const_cast<char*>(body.data()),
				static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0)
			|| !WinHttpReceiveResponse(hRequest, nullptr))
		{
			out.error = Http_LastError("send");
		}
		else
		{
			DWORD nStatus = 0, nSize = sizeof(nStatus);
			WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
				&nStatus, &nSize, WINHTTP_NO_HEADER_INDEX);
			out.nStatus = static_cast<int>(nStatus);
			bOk = true;
			for (;;)
			{
				DWORD nAvailable = 0;
				if (!WinHttpQueryDataAvailable(hRequest, &nAvailable) || !nAvailable)
					break;
				if (out.body.size() + nAvailable > kMaxResponseBytes)
				{
					out.error = "response too large";
					bOk = false;
					break;
				}
				const size_t nAt = out.body.size();
				out.body.resize(nAt + nAvailable);
				DWORD nRead = 0;
				if (!WinHttpReadData(hRequest, &out.body[nAt], nAvailable, &nRead))
				{
					out.error = Http_LastError("read");
					bOk = false;
					break;
				}
				out.body.resize(nAt + nRead);
			}
		}
		WinHttpCloseHandle(hRequest);
	}
	if (hConnect)
		WinHttpCloseHandle(hConnect);
	WinHttpCloseHandle(hSession);
	return bOk;
}
