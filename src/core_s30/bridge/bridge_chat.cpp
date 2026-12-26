//=============================================================================//
//
// Purpose: S30 client chat hook queue and callback bridge (CLIENT VM).
//
//=============================================================================//
#include <windows.h>
#include <string>
#include "bridge_chat.h"
#include "bridge_hud.h"
#include "bridge_scriptremote.h"
#include "bridge_usermessage.h"
#include "s30_log.h"

enum S30ChatKind_e
{
	S30CHAT_SYSTEM_SAYTEXT = 0,
	S30CHAT_CHATBUILDER = 1,
	S30CHAT_SAYTEXT = 2,
};

struct S30ChatItem_t
{
	int nKind;
	int nSenderSlot;
	std::string senderName;
	std::string text;
	bool bIsTeam;
	bool bIsServer;
	bool bIsAdmin;
	bool bIsPlayerChat;
	std::vector<ChatUiRun> runs;
	uint8_t payload[520];
	int nPayloadBytes;
};

static const int kChatQueueMax = 64;
static S30ChatItem_t s_queue[kChatQueueMax];
static int s_nQueueHead = 0;
static int s_nQueueCount = 0;

static bool s_bHook = false;
static bool s_bResultActive = false;
static bool s_bResultSet = false;
static bool s_bResultBlocked = false;
static std::string s_resultText;
static volatile LONG s_nCallbackErrors = 0;

bool S30Chat_HasHook(void)
{
	return s_bHook;
}

void S30Chat_SetHook(const bool bEnabled)
{
	s_bHook = bEnabled;
}

void S30Chat_ClearQueue(void)
{
	s_nQueueHead = 0;
	s_nQueueCount = 0;
}

void S30Chat_OnDisconnect(void)
{
	S30Chat_ClearQueue();
}

void S30Chat_OnVmStart(void)
{
	s_bHook = false;
	s_bResultActive = false;
	s_bResultSet = false;
	s_bResultBlocked = false;
	s_resultText.clear();
	S30Chat_ClearQueue();
}

void S30Chat_SetClientResult(const bool bBlocked, const char* pszText, const size_t nLen)
{
	if (!s_bResultActive)
		return;
	s_bResultSet = true;
	s_bResultBlocked = bBlocked;
	s_resultText.assign(pszText ? pszText : "", nLen);
}

static bool S30Chat_Enqueue(const S30ChatItem_t& item)
{
	if (s_nQueueCount >= kChatQueueMax)
		return false;
	s_queue[(s_nQueueHead + s_nQueueCount) % kChatQueueMax] = item;
	++s_nQueueCount;
	return true;
}

bool S30Chat_QueueSystemSayText(const char* pszPrefix, const char* pszMessage, const bool bAdmin)
{
	S30ChatItem_t item = {};
	item.nKind = S30CHAT_SYSTEM_SAYTEXT;
	item.nSenderSlot = -1;
	item.senderName = pszPrefix ? pszPrefix : "";
	item.text = pszMessage ? pszMessage : "";
	item.bIsTeam = false;
	item.bIsServer = true;
	item.bIsAdmin = bAdmin;
	item.bIsPlayerChat = false;
	return S30Chat_Enqueue(item);
}

bool S30Chat_QueueChatBuilder(const ChatUiChatBuilderMsg& msg)
{
	S30ChatItem_t item = {};
	item.nKind = S30CHAT_CHATBUILDER;
	item.nSenderSlot = msg.nSenderSlot;
	item.senderName = msg.senderName;
	item.text = msg.text;
	item.bIsTeam = msg.bIsTeam;
	item.bIsServer = !msg.bIsPlayerChat;
	item.bIsAdmin = msg.bIsAdmin;
	item.bIsPlayerChat = msg.bIsPlayerChat;
	item.runs = msg.runs;
	return S30Chat_Enqueue(item);
}

bool S30Chat_QueueSayText(const ChatUiSayTextMsg& msg, const uint8_t* pPayload, int nBytes)
{
	S30ChatItem_t item = {};
	if (!pPayload || nBytes <= 0 || nBytes > static_cast<int>(sizeof(item.payload)))
		return false;
	item.nKind = S30CHAT_SAYTEXT;
	item.nSenderSlot = msg.nSenderSlot;
	item.senderName.clear();
	item.text = msg.text;
	item.bIsTeam = msg.bIsTeam;
	item.bIsServer = false;
	item.bIsAdmin = false;
	item.bIsPlayerChat = true;
	memcpy(item.payload, pPayload, static_cast<size_t>(nBytes));
	item.nPayloadBytes = nBytes;
	return S30Chat_Enqueue(item);
}

void S30Chat_ChatWrite(const char* pszText, const uint8_t r, const uint8_t g, const uint8_t b)
{
	S30Hud_PrintRuns({ ChatUiRun{ r, g, b, pszText ? pszText : "" } });
}

static void S30Chat_Deliver(S30ChatItem_t& item, const std::string& text, const bool bEdited)
{
	if (item.nKind == S30CHAT_SAYTEXT)
	{
		if (!bEdited && item.nPayloadBytes > 0)
		{
			S30UserMessage_RunSayText(item.payload, item.nPayloadBytes);
			return;
		}
		S30Hud_PrintLine(text.c_str(), "");
		return;
	}
	if (item.nKind == S30CHAT_SYSTEM_SAYTEXT)
	{
		std::string prefix;
		if (item.bIsAdmin)
			prefix = "[ADMIN] ";
		prefix += item.senderName;
		S30Hud_PrintLine(text.c_str(), prefix.c_str());
		return;
	}
	if (item.bIsPlayerChat)
	{
		S30Hud_PrintPlayerChat(item.nSenderSlot, item.bIsTeam, item.senderName, text);
		return;
	}
	ChatUiChatBuilderMsg msg = {};
	msg.bIsAdmin = item.bIsAdmin;
	msg.runs = item.runs;
	if (bEdited || msg.runs.empty())
	{
		// An edit replaces the text; it keeps the first style the server sent.
		ChatUiRun first = msg.runs.empty() ? ChatUiRun{ 255, 255, 255, "" } : msg.runs[0];
		first.text = text;
		msg.runs.assign(1, first);
	}
	S30Hud_PrintChatBuilder(msg);
}

static bool S30Chat_CallHook(const S30ChatItem_t& item, bool& bOutFailed)
{
	bOutFailed = false;
	void* const pVM = S30ScriptRemote_ClientVM();
	if (!pVM)
	{
		bOutFailed = true;
		return false;
	}
	S30ScriptArg_t args[6] = {};
	args[0].eType = S30ScriptArg_t::INT;
	args[0].nInt = item.nSenderSlot;
	args[1].eType = S30ScriptArg_t::STRING;
	args[1].pszString = item.senderName.c_str();
	args[2].eType = S30ScriptArg_t::STRING;
	args[2].pszString = item.text.c_str();
	args[3].eType = S30ScriptArg_t::BOOL;
	args[3].bBool = item.bIsTeam;
	args[4].eType = S30ScriptArg_t::BOOL;
	args[4].bBool = item.bIsServer;
	args[5].eType = S30ScriptArg_t::BOOL;
	args[5].bBool = item.bIsAdmin;
	s_bResultActive = true;
	s_bResultSet = false;
	s_bResultBlocked = false;
	s_resultText = item.text;
	const int nResult = S30ScriptRemote_Call(pVM, "CodeCallback_Flowstate_OnChatMessageReceived", args, 6);
	s_bResultActive = false;
	if (nResult < 0)
	{
		bOutFailed = true;
		const LONG n = InterlockedIncrement(&s_nCallbackErrors);
		if (n <= 8 || (n % 250) == 0)
			S30Log("[FLOWSTATE] chat hook callback failed (%d), delivering original (%ld)\n", nResult, n);
		return false;
	}
	return true;
}

void S30Chat_FrameTick(void)
{
	while (s_nQueueCount > 0)
	{
		S30ChatItem_t item = s_queue[s_nQueueHead];
		s_nQueueHead = (s_nQueueHead + 1) % kChatQueueMax;
		--s_nQueueCount;

		if (item.bIsPlayerChat)
		{
			if (!S30Hud_AllowsChatMessage(item.bIsAdmin, true, item.nSenderSlot))
				continue;
		}
		else if (!S30Hud_AllowsChatMessage(item.bIsAdmin, false, item.nSenderSlot))
		{
			continue;
		}

		bool bFailed = false;
		const bool bCallOk = S30Chat_CallHook(item, bFailed);
		bool bBlocked = false;
		std::string finalText = item.text;
		if (bCallOk && !item.bIsAdmin && s_bResultSet)
		{
			bBlocked = s_bResultBlocked;
			if (!bBlocked && s_resultText != item.text)
			{
				std::string checked;
				const char* pszWhy = "";
				if (!ChatUi_ValidateChatText(s_resultText.data(), s_resultText.size(), false, 255, checked, &pszWhy)
					|| checked.empty())
				{
					static volatile LONG s_nEditDrop = 0;
					const LONG n = InterlockedIncrement(&s_nEditDrop);
					if (n <= 8 || (n % 250) == 0)
						S30Log("[FLOWSTATE] edited chat dropped: %s\n", pszWhy[0] ? pszWhy : "empty");
					continue;
				}
				finalText = checked;
			}
		}
		if (bBlocked)
			continue;
		const bool bEdited = finalText != item.text;
		S30Chat_Deliver(item, finalText, bEdited);
	}
}
