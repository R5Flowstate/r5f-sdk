//=============================================================================//
//
// Purpose: blocking HTTPS GET/POST for the native families.
//
//=============================================================================//
#include <windows.h>
#include <winhttp.h>
#include <cstring>
#include <string>
#include "natives_http.h"

static bool Https_HostOk(const char* pszHost)
{
	const size_t n = pszHost ? strlen(pszHost) : 0;
	if (!n || n > 255)
		return false;
	for (size_t i = 0; i < n; ++i)
	{
		const char c = pszHost[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-'))
			return false;
	}
	return true;
}

static bool Https_PathOk(const char* pszPath)
{
	const size_t n = pszPath ? strlen(pszPath) : 0;
	if (!n || n > 1024 || pszPath[0] != '/')
		return false;
	for (size_t i = 0; i < n; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(pszPath[i]);
		if (c <= 0x20 || c >= 0x7F || c == '\\' || c == '#')
			return false;
	}
	return true;
}

bool S30Https_Request(const char* pszHost, const char* pszPath, const std::string& body, size_t nMaxBytes, int nTimeoutMs,
	S30HttpsReply_t& out)
{
	out = S30HttpsReply_t();
	if (!Https_HostOk(pszHost) || !Https_PathOk(pszPath))
		return false;

	HINTERNET hSession = WinHttpOpen(L"R5F HTTPS/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
		WINHTTP_NO_PROXY_BYPASS, 0);
	if (!hSession)
		return false;
	DWORD nProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
	if (!WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &nProtocols, sizeof(nProtocols)))
	{
		nProtocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
		WinHttpSetOption(hSession, WINHTTP_OPTION_SECURE_PROTOCOLS, &nProtocols, sizeof(nProtocols));
	}
	WinHttpSetTimeouts(hSession, nTimeoutMs, nTimeoutMs, nTimeoutMs, nTimeoutMs);

	std::wstring host, path;
	for (const char* p = pszHost; *p; ++p)
		host.push_back(static_cast<wchar_t>(*p));
	for (const char* p = pszPath; *p; ++p)
		path.push_back(static_cast<wchar_t>(*p));

	bool bOk = false;
	HINTERNET hConnect = WinHttpConnect(hSession, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
	HINTERNET hRequest = hConnect
		? WinHttpOpenRequest(hConnect, body.empty() ? L"GET" : L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER,
			WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
		: nullptr;
	if (hRequest)
	{
		DWORD nRedirect = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
		WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &nRedirect, sizeof(nRedirect));
		const wchar_t* const pwszHeaders = body.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : L"Content-Type: application/json\r\n";
		const DWORD nHeaders = body.empty() ? 0 : static_cast<DWORD>(-1L);
		if (WinHttpSendRequest(hRequest, pwszHeaders, nHeaders, body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data()),
				static_cast<DWORD>(body.size()), static_cast<DWORD>(body.size()), 0)
			&& WinHttpReceiveResponse(hRequest, nullptr))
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
				if (out.body.size() + nAvailable > nMaxBytes)
				{
					out.bOverflow = true;
					out.body.clear();
					bOk = false;
					break;
				}
				const size_t nAt = out.body.size();
				out.body.resize(nAt + nAvailable);
				DWORD nRead = 0;
				if (!WinHttpReadData(hRequest, &out.body[nAt], nAvailable, &nRead))
				{
					out.body.clear();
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
