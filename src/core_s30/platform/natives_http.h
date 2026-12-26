#ifndef CORE_S30_NATIVES_HTTP_H
#define CORE_S30_NATIVES_HTTP_H
//=============================================================================//
//
// Purpose: blocking HTTPS GET/POST for the native families (WinHTTP, system TLS).
// Worker threads only. TLS is required, redirects are never followed, and the
// reply is refused past nMaxBytes.
//
//=============================================================================//
#include <string>

struct S30HttpsReply_t
{
	int nStatus = 0;     // 0 when no reply arrived
	bool bOverflow = false;
	std::string body;
};

// pszHost is a bare host name ([A-Za-z0-9.-]); pszPath starts with '/'. An empty
// body sends a GET, otherwise a JSON POST. The caller must allowlist the host
// with S30NetGuard_AllowHost first; this function does not. False on transport
// failure or overflow.
bool S30Https_Request(const char* pszHost, const char* pszPath, const std::string& body, size_t nMaxBytes, int nTimeoutMs,
	S30HttpsReply_t& out);

#endif // CORE_S30_NATIVES_HTTP_H
