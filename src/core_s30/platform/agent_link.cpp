//=============================================================================//
//
// Purpose: agent link natives and the loopback line socket for a local agent on
// the S30 client. Script and console requests run on the main thread (the main
// pump tick); socket threads only parse and queue. Dev only: on with -devsdk or
// -agentlink [port], off with -noagentlink. Binds 127.0.0.1, up to four local
// clients, per-launch token in platform/agentlink_client.token.
//
//   AUTH <token>                      -> OK | ERR
//   INFO <id>                         -> RESULT <id> ok {...}
//   EVAL <id> <client|ui> <code>
//   EVAL64 <id> <client|ui> <base64>  (multi-line code)
//   CMD  <id> <console line>          -> RESULT <id> ok {"ran":..,"log":[..]}
//   LOG  <id> <sinceSeq> [max]        -> RESULT <id> ok {"lines":[..],"next":N,"gap":B}
//   SCRIPT <code> / PING / FLUSH      (fire and forget)
//   A script answers an EVAL by calling AgentLink_Reply( string ).
//
//=============================================================================//
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <bcrypt.h>
#include <cctype>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <vector>
#include "console.h"
#include "main_pump.h"
#include "natives.h"
#include "s30_log.h"
#include "script_console.h"
#include "script_natives.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "bcrypt.lib")

namespace
{
	constexpr int kDefaultPort = 37020;
	constexpr const char* kTokenFile = "agentlink_client.token";
	constexpr int kLineMax = 65536;
	constexpr size_t kQueueCap = 256;
	constexpr size_t kQueueBytesMax = 8u << 20;
	constexpr size_t kOutQueueMax = 4u << 20;
	constexpr size_t kReplyMax = 64 * 1024;
	constexpr size_t kCmdMax = 8192;
	constexpr size_t kLogReplyMax = 1000;
	constexpr int kTickBudget = 16;
	constexpr int kCmdTicks = 2;
	constexpr LONG kMaxClients = 4;
	constexpr DWORD kAuthTimeoutMs = 10000;
	constexpr DWORD kSendTimeoutMs = 30000;

	struct Conn_s
	{
		std::mutex m;
		std::condition_variable outReady;
		SOCKET s = INVALID_SOCKET;
		bool open = false;
		std::deque<std::string> out;
		size_t outBytes = 0;

		~Conn_s()
		{
			if (s != INVALID_SOCKET)
				closesocket(s);
		}
	};
	using ConnPtr = std::shared_ptr<Conn_s>;

	enum class Op_t
	{
		SCRIPT,
		EVAL,
		CMD,
		INFO,
	};

	struct Request_s
	{
		Op_t op;
		std::string id;
		int nCtx;
		std::string text;
		ConnPtr conn;
	};

	struct ConsoleLine_s
	{
		uint64_t nSeq;
		std::string text;
	};

	struct ConsoleCollect_s
	{
		std::vector<std::string> lines;
	};

	struct PendingCmd_s
	{
		bool bActive = false;
		ConnPtr conn;
		std::string id;
		uint64_t nBefore = 0;
		int nTicks = 0;
	};

	bool s_bListening = false;
	int s_nPort = kDefaultPort;
	char s_szTokenFile[64] = {};
	char s_szToken[65] = {};
	SOCKET s_hListen = INVALID_SOCKET;
	volatile LONG s_nClients = 0;

	std::mutex s_queueMutex;
	std::deque<Request_s> s_queue;
	size_t s_nQueueBytes = 0;

	bool s_bCapturing = false;
	bool s_bReplied = false;
	std::string s_reply;
	PendingCmd_s s_cmd;

	bool HasToken(const char* pszLine, const char* pszToken)
	{
		const size_t nLen = strlen(pszToken);
		for (const char* p = pszLine; (p = strstr(p, pszToken)) != nullptr; p += nLen)
		{
			const bool bStart = p == pszLine || p[-1] == ' ' || p[-1] == '\t';
			const char c = p[nLen];
			if (bStart && (c == '\0' || c == ' ' || c == '\t'))
				return true;
		}
		return false;
	}

	int ParsePort(const char* pszLine)
	{
		const char* p = strstr(pszLine, "-agentlink");
		if (!p || !(p == pszLine || p[-1] == ' ') || (p[10] != '\0' && p[10] != ' '))
			return kDefaultPort;
		p += 10;
		while (*p == ' ')
			++p;
		if (*p < '0' || *p > '9')
			return kDefaultPort;
		const long nPort = strtol(p, nullptr, 10);
		return nPort > 0 && nPort <= 65535 ? static_cast<int>(nPort) : kDefaultPort;
	}

	void JsonAppendString(std::string& out, const char* psz, size_t n)
	{
		out += '"';
		for (size_t i = 0; i < n && psz[i]; ++i)
		{
			const unsigned char c = static_cast<unsigned char>(psz[i]);
			switch (c)
			{
			case '"': out += "\\\""; break;
			case '\\': out += "\\\\"; break;
			case '\n': out += "\\n"; break;
			case '\r': out += "\\r"; break;
			case '\t': out += "\\t"; break;
			default:
				if (c < 0x20)
				{
					char esc[8];
					snprintf(esc, sizeof(esc), "\\u%04x", c);
					out += esc;
				}
				else
				{
					out += static_cast<char>(c);
				}
				break;
			}
		}
		out += '"';
	}

	void JsonAppendString(std::string& out, const std::string& s)
	{
		JsonAppendString(out, s.c_str(), s.size());
	}

	void VisitCollect(const char* pszLine, unsigned int, void* pUser)
	{
		static_cast<ConsoleCollect_s*>(pUser)->lines.emplace_back(pszLine ? pszLine : "");
	}

	void VisitNone(const char*, unsigned int, void*)
	{
	}

	uint64_t ConsoleTotal(void)
	{
		return S30Console_VisitLines(VisitNone, nullptr);
	}

	// Console lines written after nSince, oldest first, at most nMax. Returns the total ever written.
	uint64_t ConsoleLinesAfter(uint64_t nSince, size_t nMax, std::vector<ConsoleLine_s>& out, bool& bGap)
	{
		ConsoleCollect_s collect;
		const uint64_t nTotal = S30Console_VisitLines(VisitCollect, &collect);
		const uint64_t nFirst = nTotal - collect.lines.size() + 1;
		bGap = nSince + 1 < nFirst;
		const uint64_t nFrom = nSince + 1 > nFirst ? nSince + 1 : nFirst;
		for (uint64_t nSeq = nFrom; nSeq <= nTotal && out.size() < nMax; ++nSeq)
			out.push_back({ nSeq, collect.lines[static_cast<size_t>(nSeq - nFirst)] });
		return nTotal;
	}

	void AppendLinesJson(std::string& json, const std::vector<ConsoleLine_s>& lines)
	{
		json += "[";
		for (size_t i = 0; i < lines.size(); ++i)
		{
			if (i)
				json += ',';
			json += "{\"seq\":" + std::to_string(lines[i].nSeq) + ",\"text\":";
			JsonAppendString(json, lines[i].text);
			json += '}';
		}
		json += "]";
	}

	void QueueSend(const ConnPtr& conn, std::string&& line)
	{
		std::lock_guard<std::mutex> lock(conn->m);
		if (!conn->open || conn->outBytes + line.size() > kOutQueueMax)
			return;
		conn->outBytes += line.size();
		conn->out.push_back(std::move(line));
		conn->outReady.notify_one();
	}

	void SendLine(const ConnPtr& conn, const char* psz)
	{
		QueueSend(conn, std::string(psz));
	}

	void SendResult(const ConnPtr& conn, const std::string& id, bool bOk, const std::string& json)
	{
		std::string line = "RESULT " + id + (bOk ? " ok " : " err ") + json + "\n";
		QueueSend(conn, std::move(line));
	}

	std::string ErrorJson(const char* pszMessage)
	{
		std::string json = "{\"message\":";
		JsonAppendString(json, pszMessage, strlen(pszMessage));
		json += '}';
		return json;
	}

	bool IsOpen(const ConnPtr& conn)
	{
		std::lock_guard<std::mutex> lock(conn->m);
		return conn->open;
	}

	void CloseConn(Conn_s& conn)
	{
		conn.open = false;
		conn.out.clear();
		conn.outBytes = 0;
		conn.outReady.notify_one();
		shutdown(conn.s, SD_BOTH);
	}

	DWORD WINAPI WriterThread(LPVOID pParam)
	{
		const ConnPtr conn = *static_cast<ConnPtr*>(pParam);
		delete static_cast<ConnPtr*>(pParam);
		for (;;)
		{
			std::string line;
			{
				std::unique_lock<std::mutex> lock(conn->m);
				conn->outReady.wait(lock, [&] { return !conn->open || !conn->out.empty(); });
				if (!conn->open)
					return 0;
				line = std::move(conn->out.front());
				conn->out.pop_front();
				conn->outBytes -= line.size();
			}
			const char* p = line.c_str();
			size_t nLeft = line.size();
			while (nLeft)
			{
				const int nSent = send(conn->s, p, static_cast<int>(nLeft), 0);
				if (nSent <= 0)
				{
					std::lock_guard<std::mutex> lock(conn->m);
					CloseConn(*conn);
					return 0;
				}
				p += nSent;
				nLeft -= static_cast<size_t>(nSent);
			}
		}
	}

	bool Enqueue(Request_s&& req)
	{
		std::lock_guard<std::mutex> lock(s_queueMutex);
		if (s_queue.size() >= kQueueCap || s_nQueueBytes + req.text.size() > kQueueBytesMax)
			return false;
		s_nQueueBytes += req.text.size();
		s_queue.push_back(std::move(req));
		return true;
	}

	bool PopRequest(Request_s& out)
	{
		std::lock_guard<std::mutex> lock(s_queueMutex);
		if (s_queue.empty())
			return false;
		out = std::move(s_queue.front());
		s_queue.pop_front();
		s_nQueueBytes -= out.text.size();
		return true;
	}

	size_t QueueCount(void)
	{
		std::lock_guard<std::mutex> lock(s_queueMutex);
		return s_queue.size();
	}

	bool IsStrictBase64(const std::string& s)
	{
		if (s.empty() || s.size() % 4)
			return false;
		size_t nPad = 0;
		for (size_t i = 0; i < s.size(); ++i)
		{
			const char c = s[i];
			if (c == '=')
			{
				if (i < s.size() - 2)
					return false;
				++nPad;
				continue;
			}
			if (nPad || !(isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '/'))
				return false;
		}
		return nPad <= 2;
	}

	std::string Base64Decode(const std::string& s)
	{
		static const char kAlphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		std::string out;
		out.reserve(s.size() / 4 * 3);
		uint32_t nAcc = 0;
		int nBits = 0;
		for (char c : s)
		{
			if (c == '=')
				break;
			const char* const p = strchr(kAlphabet, c);
			nAcc = (nAcc << 6) | static_cast<uint32_t>(p - kAlphabet);
			nBits += 6;
			if (nBits >= 8)
			{
				nBits -= 8;
				out += static_cast<char>((nAcc >> nBits) & 0xFF);
			}
		}
		return out;
	}

	bool IsValidId(const char* psz, size_t n)
	{
		if (!n || n > 32)
			return false;
		for (size_t i = 0; i < n; ++i)
		{
			if (!(isalnum(static_cast<unsigned char>(psz[i])) || psz[i] == '_' || psz[i] == '-'))
				return false;
		}
		return true;
	}

	bool SplitId(const char* pszArgs, std::string& id, const char*& pszRest)
	{
		const char* pSpace = strchr(pszArgs, ' ');
		const size_t n = pSpace ? static_cast<size_t>(pSpace - pszArgs) : strlen(pszArgs);
		if (!IsValidId(pszArgs, n))
			return false;
		id.assign(pszArgs, n);
		pszRest = pSpace ? pSpace + 1 : pszArgs + n;
		return true;
	}

	bool ParseContext(const char* psz, size_t n, int& nCtx)
	{
		if (n == 6 && strncmp(psz, "client", 6) == 0)
			nCtx = S30SCRIPT_CLIENT;
		else if (n == 2 && strncmp(psz, "ui", 2) == 0)
			nCtx = S30SCRIPT_UI;
		else
			return false;
		return true;
	}

	void HandleLog(const std::string& id, const char* pszArgs, const ConnPtr& conn)
	{
		const uint64_t nSince = strtoull(pszArgs, nullptr, 10);
		const char* pMax = strchr(pszArgs, ' ');
		size_t nMax = pMax ? static_cast<size_t>(strtoul(pMax + 1, nullptr, 10)) : 200;
		if (nMax == 0 || nMax > kLogReplyMax)
			nMax = kLogReplyMax;

		std::vector<ConsoleLine_s> lines;
		bool bGap = false;
		const uint64_t nNext = ConsoleLinesAfter(nSince, nMax, lines, bGap);
		std::string json = "{\"lines\":";
		AppendLinesJson(json, lines);
		json += ",\"next\":" + std::to_string(nNext);
		json += bGap ? ",\"gap\":true}" : ",\"gap\":false}";
		SendResult(conn, id, true, json);
	}

	void HandleLine(const ConnPtr& conn, char* pszLine, bool& bAuthed)
	{
		size_t n = strlen(pszLine);
		while (n && (pszLine[n - 1] == '\r' || pszLine[n - 1] == ' '))
			pszLine[--n] = '\0';
		if (!n)
			return;

		if (strncmp(pszLine, "AUTH ", 5) == 0)
		{
			const char* pszGiven = pszLine + 5;
			int nDiff = static_cast<int>(strlen(pszGiven)) ^ 64;
			for (int i = 0; i < 64 && pszGiven[i]; ++i)
				nDiff |= pszGiven[i] ^ s_szToken[i];
			bAuthed = nDiff == 0;
			if (!bAuthed)
			{
				// Written directly: the connection closes before its writer would run.
				send(conn->s, "ERR bad token\n", 14, 0);
				std::lock_guard<std::mutex> lock(conn->m);
				CloseConn(*conn);
				return;
			}
			const DWORD nNoTimeout = 0;
			setsockopt(conn->s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&nNoTimeout), sizeof(nNoTimeout));
			SendLine(conn, "OK\n");
			return;
		}
		if (!bAuthed)
		{
			SendLine(conn, "ERR auth first\n");
			return;
		}

		if (strcmp(pszLine, "PING") == 0)
		{
			char szReply[64];
			snprintf(szReply, sizeof(szReply), "OK queued %zu\n", QueueCount());
			SendLine(conn, szReply);
			return;
		}
		if (strcmp(pszLine, "FLUSH") == 0)
		{
			const DWORD nStart = GetTickCount();
			while (QueueCount() > 0 && GetTickCount() - nStart < 2000)
				Sleep(5);
			SendLine(conn, QueueCount() == 0 ? "OK\n" : "BUSY\n");
			return;
		}
		if (strncmp(pszLine, "SCRIPT ", 7) == 0 && pszLine[7])
		{
			SendLine(conn, Enqueue({ Op_t::SCRIPT, std::string(), S30SCRIPT_CLIENT, pszLine + 7, conn }) ? "OK\n" : "BUSY\n");
			return;
		}

		const char* pSpace = strchr(pszLine, ' ');
		if (!pSpace)
		{
			SendLine(conn, "ERR unknown op\n");
			return;
		}
		const std::string op(pszLine, static_cast<size_t>(pSpace - pszLine));

		std::string id;
		const char* pszRest = nullptr;
		if (!SplitId(pSpace + 1, id, pszRest))
		{
			SendLine(conn, "ERR bad id\n");
			return;
		}

		if (op == "INFO")
		{
			if (!Enqueue({ Op_t::INFO, id, 0, std::string(), conn }))
				SendResult(conn, id, false, ErrorJson("queue full"));
			return;
		}
		if (op == "LOG")
		{
			HandleLog(id, pszRest, conn);
			return;
		}
		if (op == "EVAL" || op == "EVAL64")
		{
			const char* pCode = strchr(pszRest, ' ');
			int nCtx = 0;
			if (!pCode || !pCode[1] || !ParseContext(pszRest, static_cast<size_t>(pCode - pszRest), nCtx))
			{
				SendResult(conn, id, false, ErrorJson("usage: EVAL <id> <client|ui> <code>"));
				return;
			}
			std::string code(pCode + 1);
			if (op == "EVAL64")
			{
				if (!IsStrictBase64(code))
				{
					SendResult(conn, id, false, ErrorJson("EVAL64 payload is not base64"));
					return;
				}
				code = Base64Decode(code);
				if (code.empty() || code.find('\0') != std::string::npos)
				{
					SendResult(conn, id, false, ErrorJson("EVAL64 payload is empty or holds a NUL byte"));
					return;
				}
			}
			if (!Enqueue({ Op_t::EVAL, id, nCtx, std::move(code), conn }))
				SendResult(conn, id, false, ErrorJson("queue full"));
			return;
		}
		if (op == "CMD")
		{
			if (!*pszRest)
			{
				SendResult(conn, id, false, ErrorJson("usage: CMD <id> <console line>"));
				return;
			}
			if (strlen(pszRest) > kCmdMax)
			{
				SendResult(conn, id, false, ErrorJson("console line too long"));
				return;
			}
			if (!Enqueue({ Op_t::CMD, id, 0, pszRest, conn }))
				SendResult(conn, id, false, ErrorJson("queue full"));
			return;
		}
		SendLine(conn, "ERR unknown op\n");
	}

	void ServeClient(const ConnPtr& conn)
	{
		const int nBufSize = kLineMax * 2;
		std::unique_ptr<char[]> buf(new (std::nothrow) char[nBufSize + 1]);
		if (!buf)
			return;
		int nUsed = 0;
		bool bAuthed = false;
		bool bDiscarding = false;

		SendLine(conn, "AGENTLINK 2 client\n");

		for (;;)
		{
			const int r = recv(conn->s, buf.get() + nUsed, nBufSize - nUsed, 0);
			if (r <= 0)
				return;
			nUsed += r;
			buf[nUsed] = '\0';

			char* pStart = buf.get();
			for (;;)
			{
				char* const pNl = static_cast<char*>(memchr(pStart, '\n', buf.get() + nUsed - pStart));
				if (!pNl)
					break;
				*pNl = '\0';
				if (bDiscarding)
					bDiscarding = false;
				else if (pNl - pStart <= kLineMax)
					HandleLine(conn, pStart, bAuthed);
				else
					SendLine(conn, "ERR line too long\n");
				pStart = pNl + 1;
			}

			const int nRest = static_cast<int>(buf.get() + nUsed - pStart);
			memmove(buf.get(), pStart, static_cast<size_t>(nRest));
			nUsed = nRest;
			if (nUsed >= nBufSize)
			{
				SendLine(conn, "ERR line too long\n");
				bDiscarding = true;
				nUsed = 0;
			}
		}
	}

	DWORD WINAPI ClientThread(LPVOID pParam)
	{
		const ConnPtr conn = *static_cast<ConnPtr*>(pParam);
		delete static_cast<ConnPtr*>(pParam);
		ServeClient(conn);
		{
			std::lock_guard<std::mutex> lock(conn->m);
			CloseConn(*conn);
		}
		InterlockedDecrement(&s_nClients);
		return 0;
	}

	DWORD WINAPI ListenThread(LPVOID)
	{
		for (;;)
		{
			sockaddr_in peer{};
			int nLen = sizeof(peer);
			const SOCKET s = accept(s_hListen, reinterpret_cast<sockaddr*>(&peer), &nLen);
			if (s == INVALID_SOCKET)
				break;
			if (peer.sin_addr.S_un.S_addr != htonl(INADDR_LOOPBACK))
			{
				closesocket(s);
				continue;
			}

			setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&kAuthTimeoutMs), sizeof(kAuthTimeoutMs));
			setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&kSendTimeoutMs), sizeof(kSendTimeoutMs));

			if (InterlockedIncrement(&s_nClients) > kMaxClients)
			{
				InterlockedDecrement(&s_nClients);
				send(s, "ERR too many clients\n", 21, 0);
				closesocket(s);
				continue;
			}
			const ConnPtr conn = std::make_shared<Conn_s>();
			conn->s = s;
			conn->open = true;

			ConnPtr* const pWriter = new ConnPtr(conn);
			const HANDLE hWriter = CreateThread(nullptr, 0, WriterThread, pWriter, 0, nullptr);
			if (!hWriter)
			{
				delete pWriter;
				InterlockedDecrement(&s_nClients);
				closesocket(s);
				continue;
			}
			CloseHandle(hWriter);

			ConnPtr* const pReader = new ConnPtr(conn);
			const HANDLE hReader = CreateThread(nullptr, 0, ClientThread, pReader, 0, nullptr);
			if (!hReader)
			{
				delete pReader;
				{
					std::lock_guard<std::mutex> lock(conn->m);
					CloseConn(*conn);
				}
				InterlockedDecrement(&s_nClients);
				continue;
			}
			CloseHandle(hReader);
		}
		return 0;
	}

	bool MakeToken(void)
	{
		unsigned char raw[32];
		if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, raw, sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG)))
			return false;
		for (int i = 0; i < 32; ++i)
			snprintf(s_szToken + i * 2, 3, "%02x", raw[i]);

		char szPath[MAX_PATH];
		const DWORD nLen = GetModuleFileNameA(nullptr, szPath, sizeof(szPath));
		if (!nLen || nLen >= sizeof(szPath))
			return false;
		char* const pSlash = strrchr(szPath, '\\');
		if (!pSlash)
			return false;
		pSlash[1] = '\0';
		if (strlen(szPath) + strlen("platform\\") + strlen(s_szTokenFile) >= sizeof(szPath))
			return false;
		strcat_s(szPath, "platform\\");
		strcat_s(szPath, s_szTokenFile);

		const HANDLE h = CreateFileA(szPath, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
		if (h == INVALID_HANDLE_VALUE)
			return false;
		DWORD nWritten = 0;
		const BOOL bWrote = WriteFile(h, s_szToken, 64, &nWritten, nullptr);
		CloseHandle(h);
		return bWrote && nWritten == 64;
	}

	void StartCommand(const Request_s& req)
	{
		s_cmd.nBefore = ConsoleTotal();
		s_cmd.conn = req.conn;
		s_cmd.id = req.id;
		s_cmd.nTicks = kCmdTicks;
		s_cmd.bActive = true;
		S30Console_Submit(req.text.c_str());
	}

	void FinishCommand(void)
	{
		std::vector<ConsoleLine_s> lines;
		bool bGap = false;
		ConsoleLinesAfter(s_cmd.nBefore, kLogReplyMax, lines, bGap);
		std::string json = "{\"ran\":true,\"log\":";
		AppendLinesJson(json, lines);
		json += '}';
		if (IsOpen(s_cmd.conn))
			SendResult(s_cmd.conn, s_cmd.id, true, json);
		s_cmd.bActive = false;
		s_cmd.conn.reset();
	}

	void RunScriptRequest(const Request_s& req)
	{
		const char* pszWhy = nullptr;
		S30Script_RunText(req.nCtx, req.text.c_str(), req.text.size(), "agent_link", &pszWhy);
	}

	void RunEvalRequest(const Request_s& req)
	{
		s_bCapturing = true;
		s_bReplied = false;
		s_reply.clear();
		const uint64_t nBefore = ConsoleTotal();

		const char* pszWhy = nullptr;
		const bool bOk = S30Script_RunText(req.nCtx, req.text.c_str(), req.text.size(), "agent_link", &pszWhy);
		s_bCapturing = false;

		std::vector<ConsoleLine_s> lines;
		bool bGap = false;
		ConsoleLinesAfter(nBefore, kLogReplyMax, lines, bGap);

		std::string json = "{\"ran\":";
		json += bOk ? "true" : "false";
		json += ",\"error\":";
		json += bOk ? "false" : "true";
		json += ",\"reply\":";
		if (s_bReplied)
			JsonAppendString(json, s_reply);
		else
			json += "null";
		json += ",\"log\":";
		AppendLinesJson(json, lines);
		if (!bOk && pszWhy)
		{
			json += ",\"message\":";
			JsonAppendString(json, pszWhy, strlen(pszWhy));
		}
		json += '}';
		SendResult(req.conn, req.id, bOk, json);
	}

	void RunInfoRequest(const Request_s& req)
	{
		std::string json = "{\"protocol\":2,\"role\":\"client\",\"game\":\"s30\",\"pid\":";
		json += std::to_string(GetCurrentProcessId());
		json += ",\"vm\":{\"client\":";
		json += S30Script_VMRunning(S30SCRIPT_CLIENT) ? "true" : "false";
		json += ",\"ui\":";
		json += S30Script_VMRunning(S30SCRIPT_UI) ? "true" : "false";
		json += "}}";
		SendResult(req.conn, req.id, true, json);
	}

	void AgentLink_Tick(void)
	{
		if (!s_bListening)
			return;

		if (s_cmd.bActive)
		{
			if (--s_cmd.nTicks > 0)
				return;
			FinishCommand();
		}

		for (int i = 0; i < kTickBudget; ++i)
		{
			Request_s req;
			if (!PopRequest(req))
				break;
			if (req.op != Op_t::SCRIPT && !IsOpen(req.conn))
				continue;

			switch (req.op)
			{
			case Op_t::SCRIPT:
				RunScriptRequest(req);
				break;
			case Op_t::EVAL:
				RunEvalRequest(req);
				break;
			case Op_t::INFO:
				RunInfoRequest(req);
				break;
			case Op_t::CMD:
				StartCommand(req);
				return;
			}
		}
	}

}

static int64_t Script_AgentLink_Reply(HSQUIRRELVM_S30 v)
{
	std::string text;
	const bool bOk = s_bCapturing && S30Sq_GetStringBounded(v, 1, text, kReplyMax);
	if (bOk)
	{
		s_bReplied = true;
		s_reply = std::move(text);
	}
	return S30Sq_ReturnBool(v, bOk);
}

static int64_t Script_AgentLink_IsActive(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnBool(v, s_bListening);
}

void S30AgentLink_Register(void)
{
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "AgentLink_Reply", "bool", "string text", Script_AgentLink_Reply);
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "AgentLink_IsActive", "bool", "", Script_AgentLink_IsActive);
}

void S30AgentLink_Install(void)
{
	const char* const pszCmd = GetCommandLineA();
	if (!pszCmd || HasToken(pszCmd, "-noagentlink"))
		return;
	if (!HasToken(pszCmd, "-devsdk") && !HasToken(pszCmd, "-agentlink"))
		return;

	s_nPort = ParsePort(pszCmd);
	if (s_nPort == kDefaultPort)
		strcpy_s(s_szTokenFile, kTokenFile);
	else
		snprintf(s_szTokenFile, sizeof(s_szTokenFile), "agentlink_client_%d.token", s_nPort);

	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
		return;
	s_hListen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (s_hListen == INVALID_SOCKET)
		return;
	// Without this another local process can bind the same port with SO_REUSEADDR.
	const BOOL bExclusive = TRUE;
	setsockopt(s_hListen, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&bExclusive), sizeof(bExclusive));
	sockaddr_in addr{};
	addr.sin_family = AF_INET;
	addr.sin_port = htons(static_cast<u_short>(s_nPort));
	addr.sin_addr.S_un.S_addr = htonl(INADDR_LOOPBACK);
	if (bind(s_hListen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(s_hListen, SOMAXCONN) != 0)
	{
		S30Log("[AGENT-LINK] bind 127.0.0.1:%d failed (%d)\n", s_nPort, WSAGetLastError());
		closesocket(s_hListen);
		s_hListen = INVALID_SOCKET;
		return;
	}
	if (!MakeToken())
	{
		S30Log("[AGENT-LINK] token write failed -- link disabled\n");
		closesocket(s_hListen);
		s_hListen = INVALID_SOCKET;
		return;
	}

	const HANDLE hThread = CreateThread(nullptr, 0, ListenThread, nullptr, 0, nullptr);
	if (!hThread)
		return;
	CloseHandle(hThread);

	S30MainPump_Register(AgentLink_Tick);
	s_bListening = true;
	S30Log("[AGENT-LINK] DEV ONLY -- full client control on 127.0.0.1:%d (token in platform/%s)\n", s_nPort, s_szTokenFile);
}
