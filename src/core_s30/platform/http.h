#ifndef CORE_S30_HTTP_H
#define CORE_S30_HTTP_H
//=============================================================================//
//
// Purpose: blocking HTTPS POST for client_s30 (WinHTTP, system TLS).
//
// Call from a worker thread, never the engine or render thread. The host must
// be allowed through the network guard first (S30NetGuard_AllowHost).
//
//=============================================================================//
#include <string>

struct S30HttpResult_t
{
	int nStatus = 0;     // HTTP status, 0 when no reply arrived
	std::string body;
	std::string error;   // transport failure text; empty when a reply arrived
};

// pszUrlBase is "host", "host:port", "https://host[:port]" or "http://host[:port]";
// a bare host is HTTPS. bAllowPlain must be set for an http:// base to be used.
bool S30Http_PostJson(const char* pszUrlBase, bool bAllowPlain, const char* pszPath, const std::string& body,
	S30HttpResult_t& out, int nTimeoutMs = 10000);

// The host part of a URL base as above ("" when it does not parse).
std::string S30Http_HostOf(const char* pszUrlBase);

#endif // CORE_S30_HTTP_H
