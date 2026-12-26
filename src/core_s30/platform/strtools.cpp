//=============================================================================//
//
// Purpose: the tier1 string helpers libimgui's text logger calls. client_s30
// does not link tier1, so the overlay console provides them here.
//
//=============================================================================//

bool V_isspace(int c)
{
	return c == ' ' || (c >= 9 && c <= 13);
}

int V_UTF8CharLength(const unsigned char input)
{
	if ((input & 0xF8) == 0xF0)
		return 4;
	if ((input & 0xF0) == 0xE0)
		return 3;
	if ((input & 0xE0) == 0xC0)
		return 2;
	return 1;
}

bool V_IsValidUTF8(const char* const pszString)
{
	const unsigned char* p = reinterpret_cast<const unsigned char*>(pszString);
	while (*p)
	{
		const int nLen = V_UTF8CharLength(*p);
		if (nLen == 1)
		{
			if (*p & 0x80)
				return false;
			++p;
			continue;
		}

		unsigned int cp = *p & (0x7F >> nLen);
		++p;
		for (int i = 1; i < nLen; ++i, ++p)
		{
			if ((*p & 0xC0) != 0x80)
				return false;
			cp = (cp << 6) | (*p & 0x3F);
		}

		const unsigned int nMin = nLen == 2 ? 0x80 : nLen == 3 ? 0x800 : 0x10000;
		if (cp < nMin || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
			return false;
	}
	return true;
}
