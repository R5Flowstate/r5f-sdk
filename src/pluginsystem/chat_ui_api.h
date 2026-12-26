#pragma once

// Engine-free helpers for the Flowstate chat and server-driven UI lanes:
// UTF-8 cuts, ChatBuilder payload split, token buckets and bang-command parsing.
// Every rule here is covered by tools/modding_tests/api_tests.cpp.

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>
#include "game/shared/chatbuilder.h"

bool ChatUi_IsValidUtf8(const char* psz, size_t nLen);
// Cuts valid UTF-8 at nMaxBytes without splitting a sequence.
std::string ChatUi_CutUtf8(const std::string& text, size_t nMaxBytes);
bool ChatUi_HasBlockedIcons(const char* psz, size_t nLen);
bool ChatUi_HasBadControl(const char* psz, size_t nLen);
// Same checks as incoming chat, then the byte cap (cut on a character boundary).
bool ChatUi_ValidateChatText(const char* psz, size_t nLen, bool bAllowIcons, size_t nCap,
	std::string& outText, const char** ppszWhy);

// Splits valid UTF-8 into chunks of at most nMaxSegBytes, at most nMaxSegs chunks.
int ChatUi_SplitText(const std::string& text, int nMaxSegBytes, int nMaxSegs, std::vector<std::string>& out);
// Builds ChatBuilder segments for one server message line in one colour.
int ChatUi_BuildSegments(const char* pszText, uint8_t r, uint8_t g, uint8_t b,
	ChatBuilderSeg_t* pOut, int nOutMax);

struct ChatUiRun
{
	uint8_t r;
	uint8_t g;
	uint8_t b;
	std::string text;
	uint16_t sustainMs = 0; // 0 = the recipient's own setting
	uint16_t fadeMs = 0;
	bool bNewLine = false; // starts a new line; the first run of a message always does
	bool bRainbow = false;
};

struct ChatUiChatBuilderMsg
{
	bool bOk;
	bool bIsPlayerChat;
	bool bIsAdmin;
	bool bIsTeam;
	uint8_t nSenderSlot;
	std::string senderName;
	std::string text;
	std::string displayText;
	std::vector<ChatUiRun> runs; // displayText as the server styled it
};
bool ChatUi_ParseChatBuilder(const uint8_t* pPayload, int nBytes, ChatUiChatBuilderMsg& out);

struct ChatUiSayTextMsg
{
	uint8_t nSenderSlot;
	std::string text;
	bool bIsTeam;
};
bool ChatUi_ParseSayText(const uint8_t* pPayload, int nBytes, ChatUiSayTextMsg& out);

// 10 burst, 4/s for server chat; 20 burst, 10/s for server-driven UI.
class ChatUiBucket
{
public:
	ChatUiBucket();
	ChatUiBucket(double flBurst, double flRatePerSec);
	void Reset();
	void ResetIfChanged(uint64_t nFingerprint);
	bool Take(double flNowSec);
	uint64_t Fingerprint() const { return m_nFingerprint; }

private:
	double m_flBurst;
	double m_flRate;
	double m_flTokens;
	double m_flLast;
	uint64_t m_nFingerprint;
	bool m_bInit;
};

class ChatUiSlotBuckets
{
public:
	static const int kSlots = 128;
	ChatUiSlotBuckets(double flBurst, double flRatePerSec);
	bool Take(int nSlot, uint64_t nFingerprint, double flNowSec);
	void ResetSlot(int nSlot);
	void ResetAll();

private:
	ChatUiBucket m_Buckets[kSlots];
};

struct ChatUiCommand
{
	std::string name;
	std::vector<std::string> args;
	bool bTooManyArgs;
};
// True for "!name args" with a valid name; name is lowercased.
bool ChatUi_ParseBangCommand(const char* pszText, ChatUiCommand& out);
bool ChatUi_CommandNameOk(const char* pszName, size_t nLen);
