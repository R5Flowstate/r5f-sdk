#include "chat_ui_api.h"
#include <string.h>

bool ChatUi_IsValidUtf8(const char* psz, size_t nLen)
{
	if (!psz && nLen)
		return false;
	size_t i = 0;
	while (i < nLen)
	{
		const unsigned char c = static_cast<unsigned char>(psz[i]);
		if (c < 0x80)
		{
			++i;
			continue;
		}
		if (c >= 0xC2 && c <= 0xDF)
		{
			if (i + 1 >= nLen || (static_cast<unsigned char>(psz[i + 1]) & 0xC0) != 0x80)
				return false;
			i += 2;
			continue;
		}
		if (c == 0xE0)
		{
			if (i + 2 >= nLen || static_cast<unsigned char>(psz[i + 1]) < 0xA0
				|| static_cast<unsigned char>(psz[i + 1]) > 0xBF
				|| (static_cast<unsigned char>(psz[i + 2]) & 0xC0) != 0x80)
				return false;
			i += 3;
			continue;
		}
		if (c >= 0xE1 && c <= 0xEC)
		{
			if (i + 2 >= nLen || (static_cast<unsigned char>(psz[i + 1]) & 0xC0) != 0x80
				|| (static_cast<unsigned char>(psz[i + 2]) & 0xC0) != 0x80)
				return false;
			i += 3;
			continue;
		}
		if (c == 0xED)
		{
			if (i + 2 >= nLen || static_cast<unsigned char>(psz[i + 1]) < 0x80
				|| static_cast<unsigned char>(psz[i + 1]) > 0x9F
				|| (static_cast<unsigned char>(psz[i + 2]) & 0xC0) != 0x80)
				return false;
			i += 3;
			continue;
		}
		if (c == 0xEE || c == 0xEF)
		{
			if (i + 2 >= nLen || (static_cast<unsigned char>(psz[i + 1]) & 0xC0) != 0x80
				|| (static_cast<unsigned char>(psz[i + 2]) & 0xC0) != 0x80)
				return false;
			i += 3;
			continue;
		}
		if (c == 0xF0)
		{
			if (i + 3 >= nLen || static_cast<unsigned char>(psz[i + 1]) < 0x90
				|| static_cast<unsigned char>(psz[i + 1]) > 0xBF
				|| (static_cast<unsigned char>(psz[i + 2]) & 0xC0) != 0x80
				|| (static_cast<unsigned char>(psz[i + 3]) & 0xC0) != 0x80)
				return false;
			i += 4;
			continue;
		}
		if (c >= 0xF1 && c <= 0xF3)
		{
			if (i + 3 >= nLen || (static_cast<unsigned char>(psz[i + 1]) & 0xC0) != 0x80
				|| (static_cast<unsigned char>(psz[i + 2]) & 0xC0) != 0x80
				|| (static_cast<unsigned char>(psz[i + 3]) & 0xC0) != 0x80)
				return false;
			i += 4;
			continue;
		}
		if (c == 0xF4)
		{
			if (i + 3 >= nLen || static_cast<unsigned char>(psz[i + 1]) < 0x80
				|| static_cast<unsigned char>(psz[i + 1]) > 0x8F
				|| (static_cast<unsigned char>(psz[i + 2]) & 0xC0) != 0x80
				|| (static_cast<unsigned char>(psz[i + 3]) & 0xC0) != 0x80)
				return false;
			i += 4;
			continue;
		}
		return false;
	}
	return true;
}

std::string ChatUi_CutUtf8(const std::string& text, size_t nMaxBytes)
{
	if (text.size() <= nMaxBytes)
		return text;
	size_t n = nMaxBytes;
	while (n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80)
		--n;
	return text.substr(0, n);
}

bool ChatUi_HasBlockedIcons(const char* psz, size_t nLen)
{
	if (!psz)
		return false;
	const unsigned char* const p = reinterpret_cast<const unsigned char*>(psz);
	size_t i = 0;
	while (i < nLen && i < 2048)
	{
		if (p[i] == 0xF3 && i + 1 < nLen && p[i + 1] == 0xB0)
			return true;
		if (p[i] == 0xEF && i + 1 < nLen && p[i + 1] >= 0x80 && p[i + 1] <= 0xBF)
			return true;
		const unsigned char c = p[i];
		if (c <= 0x7F)
		{
			++i;
			continue;
		}
		if (c <= 0xBF || c == 0xC0 || c == 0xC1 || c >= 0xF5)
		{
			++i;
			continue;
		}
		if (c <= 0xDF)
		{
			if (i + 1 >= nLen || (p[i + 1] & 0xC0) != 0x80)
			{
				++i;
				continue;
			}
			i += 2;
			continue;
		}
		if (c <= 0xEF)
		{
			unsigned char lo = 0x80;
			unsigned char hi = 0xBF;
			if (c == 0xE0)
				lo = 0xA0;
			else if (c == 0xED)
				hi = 0x9F;
			if (i + 2 >= nLen || p[i + 1] < lo || p[i + 1] > hi || (p[i + 2] & 0xC0) != 0x80)
			{
				++i;
				continue;
			}
			i += 3;
			continue;
		}
		unsigned char lo = 0x80;
		unsigned char hi = 0xBF;
		if (c == 0xF0)
			lo = 0x90;
		else if (c == 0xF4)
			hi = 0x8F;
		if (i + 3 >= nLen || p[i + 1] < lo || p[i + 1] > hi
			|| (p[i + 2] & 0xC0) != 0x80 || (p[i + 3] & 0xC0) != 0x80)
		{
			++i;
			continue;
		}
		i += 4;
	}
	return false;
}

bool ChatUi_HasBadControl(const char* psz, size_t nLen)
{
	if (!psz)
		return false;
	for (size_t i = 0; i < nLen; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(psz[i]);
		if (c < 32 && c != '\t' && c != '\n' && c != '\r')
			return true;
		if (c == 0x7F)
			return true;
	}
	return false;
}

bool ChatUi_ValidateChatText(const char* psz, size_t nLen, bool bAllowIcons, size_t nCap,
	std::string& outText, const char** ppszWhy)
{
	if (ppszWhy)
		*ppszWhy = "";
	outText.clear();
	if (nLen && !psz)
	{
		if (ppszWhy)
			*ppszWhy = "null";
		return false;
	}
	if (!ChatUi_IsValidUtf8(psz, nLen))
	{
		if (ppszWhy)
			*ppszWhy = "utf8";
		return false;
	}
	if (!bAllowIcons && ChatUi_HasBlockedIcons(psz, nLen))
	{
		if (ppszWhy)
			*ppszWhy = "icon";
		return false;
	}
	if (ChatUi_HasBadControl(psz, nLen))
	{
		if (ppszWhy)
			*ppszWhy = "control";
		return false;
	}
	std::string text(psz ? psz : "", nLen);
	outText = ChatUi_CutUtf8(text, nCap);
	return true;
}

int ChatUi_SplitText(const std::string& text, int nMaxSegBytes, int nMaxSegs, std::vector<std::string>& out)
{
	out.clear();
	if (text.empty() || nMaxSegBytes <= 0 || nMaxSegs <= 0)
		return 0;
	const int nLen = static_cast<int>(text.size());
	int nPos = 0;
	while (nPos < nLen && static_cast<int>(out.size()) < nMaxSegs)
	{
		int nEnd = nPos + nMaxSegBytes;
		if (nEnd > nLen)
			nEnd = nLen;
		if (nEnd < nLen)
		{
			while (nEnd > nPos && (static_cast<unsigned char>(text[nEnd]) & 0xC0) == 0x80)
				--nEnd;
			if (nEnd == nPos)
				nEnd = nPos + nMaxSegBytes;
		}
		out.push_back(text.substr(static_cast<size_t>(nPos), static_cast<size_t>(nEnd - nPos)));
		nPos = nEnd;
	}
	return static_cast<int>(out.size());
}

int ChatUi_BuildSegments(const char* pszText, uint8_t r, uint8_t g, uint8_t b,
	ChatBuilderSeg_t* pOut, int nOutMax)
{
	if (!pOut || nOutMax <= 0)
		return 0;
	std::vector<std::string> parts;
	ChatUi_SplitText(pszText ? pszText : "", kChatBuilderMaxSegText,
		nOutMax < kChatBuilderMaxSegments ? nOutMax : kChatBuilderMaxSegments, parts);
	int nCount = 0;
	for (const std::string& part : parts)
	{
		if (nCount >= nOutMax || nCount >= kChatBuilderMaxSegments)
			break;
		char szIn[kChatBuilderMaxSegText + 1];
		const size_t nCopy = part.size() < kChatBuilderMaxSegText ? part.size() : kChatBuilderMaxSegText;
		memcpy(szIn, part.data(), nCopy);
		szIn[nCopy] = '\0';
		ChatBuilderSeg_t seg = {};
		const int nLen = ChatBuilder_SanitizeText(szIn, seg.text, kChatBuilderMaxSegText);
		if (nLen <= 0)
			continue;
		seg.op = CHATBUILDER_OP_TEXT;
		seg.flags = nCount == 0 ? CHATBUILDER_F_NEWLINE : 0;
		seg.r = r;
		seg.g = g;
		seg.b = b;
		seg.textLen = static_cast<uint8_t>(nLen);
		pOut[nCount++] = seg;
	}
	return nCount;
}

bool ChatUi_ParseChatBuilder(const uint8_t* pPayload, int nBytes, ChatUiChatBuilderMsg& out)
{
	out = ChatUiChatBuilderMsg();
	if (!pPayload || nBytes < kChatBuilderStreamHeaderBytes)
		return false;
	const uint8_t nFlags = pPayload[0];
	const uint8_t nSegments = pPayload[1];
	if (nSegments > kChatBuilderMaxSegments)
		return false;
	out.bIsAdmin = (nFlags & CHATBUILDER_SF_ADMIN) != 0;
	out.bIsPlayerChat = (nFlags & CHATBUILDER_SF_PLAYERCHAT) != 0;
	out.nSenderSlot = pPayload[2];

	struct RawSeg_t
	{
		uint8_t flags;
		uint8_t r;
		uint8_t g;
		uint8_t b;
		uint16_t sustainMs;
		uint16_t fadeMs;
		bool bRainbow;
		std::string text;
	};
	RawSeg_t segs[kChatBuilderMaxSegments];
	int nRead = 0;
	int off = kChatBuilderStreamHeaderBytes;
	for (int i = 0; i < nSegments; ++i)
	{
		if (off + kChatBuilderSegHeaderBytes > nBytes)
			return false;
		const uint8_t nSegFlags = pPayload[off + 1];
		const uint8_t r = pPayload[off + 2];
		const uint8_t g = pPayload[off + 3];
		const uint8_t b = pPayload[off + 4];
		const uint16_t nSustain = static_cast<uint16_t>(pPayload[off + 5] | (pPayload[off + 6] << 8));
		const uint16_t nFade = static_cast<uint16_t>(pPayload[off + 7] | (pPayload[off + 8] << 8));
		const bool bRainbow = pPayload[off] == CHATBUILDER_OP_RAINBOW;
		const uint8_t nTextLen = pPayload[off + 9];
		off += kChatBuilderSegHeaderBytes;
		if (nTextLen > kChatBuilderMaxSegText || off + nTextLen > nBytes)
			return false;
		segs[nRead].flags = nSegFlags;
		segs[nRead].r = r;
		segs[nRead].g = g;
		segs[nRead].b = b;
		segs[nRead].sustainMs = nSustain < kChatBuilderMaxSustainMs ? nSustain : kChatBuilderMaxSustainMs;
		segs[nRead].fadeMs = nFade < kChatBuilderMaxFadeMs ? nFade : kChatBuilderMaxFadeMs;
		segs[nRead].bRainbow = bRainbow;
		segs[nRead].text.assign(reinterpret_cast<const char*>(pPayload + off), nTextLen);
		++nRead;
		off += nTextLen;
	}

	out.displayText.clear();
	for (int i = 0; i < nRead; ++i)
	{
		const bool bNewLine = (segs[i].flags & CHATBUILDER_F_NEWLINE) != 0;
		if (bNewLine && !out.displayText.empty())
			out.displayText.push_back(' ');
		out.displayText += segs[i].text;
		out.runs.push_back({ segs[i].r, segs[i].g, segs[i].b, segs[i].text,
			segs[i].sustainMs, segs[i].fadeMs, bNewLine, segs[i].bRainbow });
	}
	if (out.bIsPlayerChat)
	{
		if (nRead > 0)
		{
			std::string name = segs[0].text;
			if (name.size() >= 2 && name.compare(name.size() - 2, 2, ": ") == 0)
				name.resize(name.size() - 2);
			else if (!name.empty() && name[name.size() - 1] == ':')
				name.resize(name.size() - 1);
			out.senderName = name;
			out.bIsTeam = segs[0].r == 110 && segs[0].g == 190 && segs[0].b == 255;
			for (int i = 1; i < nRead; ++i)
				out.text += segs[i].text;
		}
	}
	else
	{
		out.text = out.displayText;
		out.bIsTeam = false;
	}
	out.bOk = true;
	return true;
}

bool ChatUi_ParseSayText(const uint8_t* pPayload, int nBytes, ChatUiSayTextMsg& out)
{
	out = ChatUiSayTextMsg();
	if (!pPayload || nBytes < 2)
		return false;
	out.nSenderSlot = pPayload[0];
	int pos = 1;
	std::string text;
	while (pos < nBytes && pPayload[pos] != 0)
	{
		if (text.size() < 512)
			text.push_back(static_cast<char>(pPayload[pos]));
		++pos;
	}
	if (pos >= nBytes)
		return false;
	++pos;
	out.text = text;
	out.bIsTeam = pos < nBytes ? (pPayload[pos] & 1) != 0 : false;
	return true;
}

ChatUiBucket::ChatUiBucket()
	: m_flBurst(0.0), m_flRate(0.0), m_flTokens(0.0), m_flLast(0.0), m_nFingerprint(0), m_bInit(false)
{
}

ChatUiBucket::ChatUiBucket(double flBurst, double flRatePerSec)
	: m_flBurst(flBurst), m_flRate(flRatePerSec), m_flTokens(flBurst), m_flLast(0.0), m_nFingerprint(0), m_bInit(false)
{
}

void ChatUiBucket::Reset()
{
	m_flTokens = m_flBurst;
	m_flLast = 0.0;
	m_bInit = false;
}

void ChatUiBucket::ResetIfChanged(uint64_t nFingerprint)
{
	if (nFingerprint != m_nFingerprint)
	{
		m_nFingerprint = nFingerprint;
		Reset();
	}
}

bool ChatUiBucket::Take(double flNowSec)
{
	if (!m_bInit)
	{
		m_bInit = true;
		m_flTokens = m_flBurst;
		m_flLast = flNowSec;
	}
	else
	{
		if (flNowSec > m_flLast)
		{
			m_flTokens += (flNowSec - m_flLast) * m_flRate;
			if (m_flTokens > m_flBurst)
				m_flTokens = m_flBurst;
			m_flLast = flNowSec;
		}
		else if (flNowSec < m_flLast)
		{
			m_flLast = flNowSec;
		}
	}
	if (m_flTokens < 1.0)
		return false;
	m_flTokens -= 1.0;
	return true;
}

ChatUiSlotBuckets::ChatUiSlotBuckets(double flBurst, double flRatePerSec)
{
	for (int i = 0; i < kSlots; ++i)
		m_Buckets[i] = ChatUiBucket(flBurst, flRatePerSec);
}

bool ChatUiSlotBuckets::Take(int nSlot, uint64_t nFingerprint, double flNowSec)
{
	if (nSlot < 0 || nSlot >= kSlots)
		return false;
	m_Buckets[nSlot].ResetIfChanged(nFingerprint);
	return m_Buckets[nSlot].Take(flNowSec);
}

void ChatUiSlotBuckets::ResetSlot(int nSlot)
{
	if (nSlot >= 0 && nSlot < kSlots)
		m_Buckets[nSlot].Reset();
}

void ChatUiSlotBuckets::ResetAll()
{
	for (int i = 0; i < kSlots; ++i)
		m_Buckets[i].Reset();
}

bool ChatUi_CommandNameOk(const char* pszName, size_t nLen)
{
	if (!pszName || nLen < 1 || nLen > 32)
		return false;
	for (size_t i = 0; i < nLen; ++i)
	{
		const unsigned char c = static_cast<unsigned char>(pszName[i]);
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

bool ChatUi_ParseBangCommand(const char* pszText, ChatUiCommand& out)
{
	out = ChatUiCommand();
	out.bTooManyArgs = false;
	if (!pszText || pszText[0] != '!')
		return false;
	size_t i = 1;
	while (pszText[i] == ' ' || pszText[i] == '\t')
		++i;
	if (!pszText[i])
		return false;
	std::string name;
	while (pszText[i] && pszText[i] != ' ' && pszText[i] != '\t')
	{
		if (name.size() >= 32)
			return false;
		unsigned char c = static_cast<unsigned char>(pszText[i]);
		if (c >= 'A' && c <= 'Z')
			c = static_cast<unsigned char>(c - 'A' + 'a');
		name.push_back(static_cast<char>(c));
		++i;
	}
	if (!ChatUi_CommandNameOk(name.c_str(), name.size()))
		return false;
	out.name = name;
	while (pszText[i])
	{
		while (pszText[i] == ' ' || pszText[i] == '\t')
			++i;
		if (!pszText[i])
			break;
		std::string arg;
		bool bQuote = false;
		bool bAny = false;
		while (pszText[i])
		{
			const char c = pszText[i];
			if (c == '"')
			{
				bQuote = !bQuote;
				bAny = true;
				++i;
				continue;
			}
			if (!bQuote && (c == ' ' || c == '\t'))
				break;
			bAny = true;
			if (arg.size() < 1024)
				arg.push_back(c);
			++i;
		}
		if (!bAny)
			break;
		if (out.args.size() >= 32)
		{
			out.bTooManyArgs = true;
			break;
		}
		out.args.push_back(arg);
	}
	return true;
}
