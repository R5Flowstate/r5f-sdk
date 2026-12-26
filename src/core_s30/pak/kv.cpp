//=============================================================================//
//
// Purpose: minimal KeyValues text reader/writer for client_s30's own files.
//
//=============================================================================//
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "kv.h"

struct KvLexer_t
{
	const char* p;
	const char* end;

	void SkipSpace()
	{
		for (;;)
		{
			while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n'))
				++p;
			if (p + 1 < end && p[0] == '/' && p[1] == '/')
			{
				while (p < end && *p != '\n')
					++p;
				continue;
			}
			return;
		}
	}

	// 0 end, 1 string, 2 '{', 3 '}'
	int Next(std::string& tok)
	{
		SkipSpace();
		if (p >= end)
			return 0;
		if (*p == '{' || *p == '}')
			return *p++ == '{' ? 2 : 3;
		tok.clear();
		if (*p == '"')
		{
			++p;
			while (p < end && *p != '"')
				tok.push_back(*p++);
			if (p < end)
				++p;
			return 1;
		}
		while (p < end && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n' && *p != '{' && *p != '}' && *p != '"')
			tok.push_back(*p++);
		return 1;
	}
};

static bool Kv_ParseBlock(KvLexer_t& lex, KvNode_t& parent, int nDepth)
{
	if (nDepth > 32)
		return false;
	std::string key, value;
	for (;;)
	{
		const int t = lex.Next(key);
		if (t == 0 || t == 3)
			return true;
		if (t != 1)
			return false;
		KvNode_t node;
		node.key = key;
		const int t2 = lex.Next(value);
		if (t2 == 2)
		{
			if (!Kv_ParseBlock(lex, node, nDepth + 1))
				return false;
		}
		else if (t2 == 1)
			node.value = value;
		else
			return false;
		parent.children.push_back(std::move(node));
	}
}

bool Kv_Parse(const char* pText, size_t nLen, KvNode_t& root)
{
	KvLexer_t lex{ pText, pText + nLen };
	return Kv_ParseBlock(lex, root, 0);
}

bool Kv_ParseFile(const char* pszPath, KvNode_t& root, size_t nMaxBytes)
{
	FILE* f = nullptr;
	if (fopen_s(&f, pszPath, "rb") != 0 || !f)
		return false;
	std::string text;
	char buf[16384];
	size_t n;
	while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && text.size() < nMaxBytes)
		text.append(buf, n);
	fclose(f);
	return Kv_Parse(text.data(), text.size(), root);
}

const KvNode_t* Kv_Find(const KvNode_t& node, const char* pszKey)
{
	for (const KvNode_t& child : node.children)
		if (!_stricmp(child.key.c_str(), pszKey))
			return &child;
	return nullptr;
}

int Kv_GetInt(const KvNode_t& node, const char* pszKey, int nFallback)
{
	const KvNode_t* const pChild = Kv_Find(node, pszKey);
	if (!pChild || pChild->value.empty())
		return nFallback;
	char* pEnd = nullptr;
	const long nValue = strtol(pChild->value.c_str(), &pEnd, 10);
	return pEnd && !*pEnd ? static_cast<int>(nValue) : nFallback;
}

void Kv_Write(const KvNode_t& node, std::string& out, int nDepth)
{
	const std::string indent(static_cast<size_t>(nDepth), '\t');
	for (const KvNode_t& child : node.children)
	{
		out += indent + "\"" + child.key + "\"";
		if (child.children.empty())
		{
			out += "\t\t\"" + child.value + "\"\n";
			continue;
		}
		out += "\n" + indent + "{\n";
		Kv_Write(child, out, nDepth + 1);
		out += indent + "}\n";
	}
}
