//=============================================================================//
//
// Purpose: mod script wraps on the S30 CLIENT and UI VMs (see header).
//
// Same rewrite and the same chain order as the S21 client: the first-loaded
// mod sits next to the base, a replace takes the base's place, two replaces of
// one target cancel each other. The chains per VM are built again whenever the
// session mask changes which mods are on.
//
//=============================================================================//
#include <windows.h>
#include <algorithm>
#include <memory>
#include <string>
#include <vector>
#include "mods.h"
#include "mods_scriptwraps.h"
#include "s30_log.h"

static const size_t kMaxChains = 256;
static const size_t kMaxEditsPerFile = 512;
static const size_t kMaxSourceBytes = 4 * 1024 * 1024;

struct WrapChain_t
{
	std::string target;
	std::string replaceFn;
	std::string replaceMod;
	std::vector<std::string> wraps; // load order; the first loaded sits next to the base
	std::vector<std::string> mods;
};

struct WrapDef_t
{
	size_t lineStart;
	size_t namePos;
	std::string returnType;
	std::string params;
	std::vector<std::string> names;
};

static const char* ModWraps_VmName(int nVmBit)
{
	return nVmBit == S30_MODWRAP_UI ? "UI" : nVmBit == S30_MODWRAP_CLIENT ? "CLIENT" : "SERVER";
}

static SRWLOCK s_chainsLock = SRWLOCK_INIT;
static volatile LONG s_nWrapReload = 0;

void S30ModWraps_DevReload(void)
{
	InterlockedIncrement(&s_nWrapReload);
}

static std::shared_ptr<const std::vector<WrapChain_t>> ModWraps_GetChains(int nVmBit)
{
	const int nSlot = nVmBit == S30_MODWRAP_UI ? 1 : 0;
	static std::shared_ptr<const std::vector<WrapChain_t>> s_chains[2];
	static unsigned s_nEpoch[2] = { ~0u, ~0u };
	static LONG s_nReload[2] = { -1, -1 };
	const unsigned nEpoch = S30Mods_SessionEpoch();
	const LONG nReload = InterlockedCompareExchange(&s_nWrapReload, 0, 0);
	AcquireSRWLockShared(&s_chainsLock);
	if (s_chains[nSlot] && s_nEpoch[nSlot] == nEpoch && s_nReload[nSlot] == nReload)
	{
		std::shared_ptr<const std::vector<WrapChain_t>> held = s_chains[nSlot];
		ReleaseSRWLockShared(&s_chainsLock);
		return held;
	}
	ReleaseSRWLockShared(&s_chainsLock);

	AcquireSRWLockExclusive(&s_chainsLock);
	if (!s_chains[nSlot] || s_nEpoch[nSlot] != nEpoch || s_nReload[nSlot] != nReload)
	{
		s_nEpoch[nSlot] = nEpoch;
		s_nReload[nSlot] = nReload;
		std::shared_ptr<std::vector<WrapChain_t>> chains = std::make_shared<std::vector<WrapChain_t>>();
		const int nBit = nVmBit;
		for (const S30Mod_t* pMod : S30Mods_Resolved())
		{
			if (!pMod->enabled)
				continue;
			if (!pMod->hasScripts)
				continue;
			for (const S30ModWrap_t& wrap : pMod->scriptWraps)
			{
				if (!(wrap.vmMask & nBit))
					continue;
				auto it = std::find_if(chains->begin(), chains->end(), [&](const WrapChain_t& c) { return c.target == wrap.target; });
				if (it == chains->end())
				{
					if (chains->size() >= kMaxChains)
					{
						S30Log("[MOD-WRAP] more than %zu wrapped functions across mods; '%s' from '%s' not armed\n",
							kMaxChains, wrap.target.c_str(), pMod->id.c_str());
						continue;
					}
					chains->emplace_back();
					it = chains->end() - 1;
					it->target = wrap.target;
				}
				if (wrap.replace)
				{
					if (!it->replaceMod.empty())
					{
						if (it->replaceMod != "*")
							S30Log("[MOD-WRAP] %s: mods '%s' and '%s' both replace '%s'; neither replace is applied\n",
								ModWraps_VmName(nBit), it->replaceMod.c_str(), pMod->id.c_str(), it->target.c_str());
						it->replaceMod = "*";
						continue;
					}
					it->replaceFn = wrap.function;
					it->replaceMod = pMod->id;
					continue;
				}
				it->wraps.push_back(wrap.function);
				it->mods.push_back(pMod->id);
			}
		}
		for (WrapChain_t& chain : *chains)
			if (chain.replaceMod == "*")
				chain.replaceFn.clear();
		if (!chains->empty())
			S30Log("[MOD-WRAP] %s: %zu wrapped function(s) armed\n", ModWraps_VmName(nBit), chains->size());
		s_chains[nSlot] = std::move(chains);
	}
	std::shared_ptr<const std::vector<WrapChain_t>> held = s_chains[nSlot];
	ReleaseSRWLockExclusive(&s_chainsLock);
	return held;
}

bool S30ModWraps_Any(int nVmBit)
{
	std::shared_ptr<const std::vector<WrapChain_t>> chains = ModWraps_GetChains(nVmBit);
	return !chains->empty();
}

//-----------------------------------------------------------------------------
// Definition parsing. Anything the chain cannot forward exactly (variadics,
// untyped parameters) leaves the file as it is.
//-----------------------------------------------------------------------------
static bool ModWraps_IsIdentChar(char c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

static void ModWraps_Trim(std::string& s)
{
	const size_t b = s.find_first_not_of(" \t\r\n");
	if (b == std::string::npos)
	{
		s.clear();
		return;
	}
	s = s.substr(b, s.find_last_not_of(" \t\r\n") - b + 1);
}

// Index after a string literal or comment starting at i, or i when there is none.
static size_t ModWraps_SkipLiteral(const std::string& text, size_t i)
{
	const size_t n = text.size();
	if (text[i] == '"' || text[i] == '\'')
	{
		const char q = text[i++];
		while (i < n && text[i] != q && text[i] != '\n')
		{
			if (text[i] == '\\' && i + 1 < n)
				++i;
			++i;
		}
		return i < n ? i + 1 : n;
	}
	if (text[i] == '/' && i + 1 < n && text[i + 1] == '/')
	{
		const size_t e = text.find('\n', i);
		return e == std::string::npos ? n : e;
	}
	if (text[i] == '/' && i + 1 < n && text[i + 1] == '*')
	{
		const size_t e = text.find("*/", i + 2);
		return e == std::string::npos ? n : e + 2;
	}
	return i;
}

static bool ModWraps_SplitParams(const std::string& raw, WrapDef_t& def)
{
	std::string flat;
	for (size_t i = 0; i < raw.size();)
	{
		const size_t j = ModWraps_SkipLiteral(raw, i);
		if (j != i)
		{
			if (raw[i] == '"' || raw[i] == '\'')
				flat.append(raw, i, j - i);
			else
				flat.push_back(' ');
			i = j;
			continue;
		}
		const char c = raw[i++];
		flat.push_back((c == '\n' || c == '\r' || c == '\t') ? ' ' : c);
	}
	ModWraps_Trim(flat);
	def.params = flat;
	if (flat.empty())
		return true;

	std::vector<std::string> parts;
	int nDepth = 0;
	size_t nStart = 0;
	for (size_t i = 0; i < flat.size(); ++i)
	{
		const size_t j = ModWraps_SkipLiteral(flat, i);
		if (j != i)
		{
			i = j - 1;
			continue;
		}
		const char c = flat[i];
		if (c == '(' || c == '<' || c == '[' || c == '{')
			++nDepth;
		else if (c == ')' || c == '>' || c == ']' || c == '}')
			--nDepth;
		else if (c == ',' && nDepth == 0)
		{
			parts.push_back(flat.substr(nStart, i - nStart));
			nStart = i + 1;
		}
	}
	parts.push_back(flat.substr(nStart));

	for (std::string part : parts)
	{
		if (part.find("...") != std::string::npos)
			return false;
		int d = 0;
		for (size_t i = 0; i < part.size(); ++i)
		{
			const char c = part[i];
			if (c == '(' || c == '<' || c == '[' || c == '{')
				++d;
			else if (c == ')' || c == '>' || c == ']' || c == '}')
				--d;
			else if (c == '=' && d == 0)
			{
				part.resize(i);
				break;
			}
		}
		ModWraps_Trim(part);
		const size_t e = part.size();
		size_t b = e;
		while (b > 0 && ModWraps_IsIdentChar(part[b - 1]))
			--b;
		if (b == e || b == 0)
			return false;
		std::string type = part.substr(0, b);
		ModWraps_Trim(type);
		if (type.empty())
			return false;
		def.names.push_back(part.substr(b, e - b));
	}
	return true;
}

static void ModWraps_FindDefinitions(const std::string& text, const std::string& target, std::vector<WrapDef_t>& out, const char* pszSourceName)
{
	const size_t nTarget = target.size();
	for (size_t pos = text.find(target); pos != std::string::npos; pos = text.find(target, pos + nTarget))
	{
		const size_t after = pos + nTarget;
		if (after < text.size() && ModWraps_IsIdentChar(text[after]))
			continue;
		size_t b = pos;
		while (b > 0 && (text[b - 1] == ' ' || text[b - 1] == '\t'))
			--b;
		if (b == pos || b < 8 || text.compare(b - 8, 8, "function") != 0)
			continue;
		const size_t fnPos = b - 8;
		if (fnPos > 0 && ModWraps_IsIdentChar(text[fnPos - 1]))
			continue;
		size_t q = after;
		while (q < text.size() && (text[q] == ' ' || text[q] == '\t'))
			++q;
		if (q >= text.size() || text[q] != '(')
			continue;
		const size_t nl = fnPos > 0 ? text.rfind('\n', fnPos - 1) : std::string::npos;
		const size_t lineStart = nl == std::string::npos ? 0 : nl + 1;
		std::string prefix = text.substr(lineStart, fnPos - lineStart);
		ModWraps_Trim(prefix);
		if (prefix.empty() || prefix.find_first_of("=;{}\"#") != std::string::npos || prefix.find("//") != std::string::npos
			|| prefix.compare(0, 6, "global") == 0)
			continue;

		int nDepth = 0;
		size_t close = std::string::npos;
		for (size_t i = q; i < text.size(); ++i)
		{
			const size_t j = ModWraps_SkipLiteral(text, i);
			if (j != i)
			{
				i = j - 1;
				continue;
			}
			if (text[i] == '(')
				++nDepth;
			else if (text[i] == ')' && --nDepth == 0)
			{
				close = i;
				break;
			}
		}
		if (close == std::string::npos)
			continue;
		size_t k = close + 1;
		while (k < text.size())
		{
			const size_t j = ModWraps_SkipLiteral(text, k);
			if (j != k)
			{
				k = j;
				continue;
			}
			if (text[k] == ' ' || text[k] == '\t' || text[k] == '\r' || text[k] == '\n')
			{
				++k;
				continue;
			}
			break;
		}
		if (k >= text.size() || text[k] != '{')
			continue;

		WrapDef_t def;
		def.lineStart = lineStart;
		def.namePos = pos;
		def.returnType = prefix;
		if (!ModWraps_SplitParams(text.substr(q + 1, close - q - 1), def))
		{
			S30Log("[MOD-WRAP] '%s' in '%s' has variadic or untyped parameters; it cannot be wrapped\n", target.c_str(), pszSourceName);
			continue;
		}
		out.push_back(def);
	}
}

static std::string ModWraps_BuildChain(const WrapChain_t& chain, const WrapDef_t& def)
{
	const std::string& ret = def.returnType;
	const std::string retKw = ret == "void" ? "" : "return ";
	std::string args;
	for (size_t i = 0; i < def.names.size(); ++i)
		args += (i ? ", " : "") + def.names[i];
	const std::string params = def.params.empty() ? "" : " " + def.params + " ";
	const std::string inner = chain.replaceFn.empty() ? chain.target + "__mw_base" : chain.replaceFn;
	std::string gen;
	if (chain.wraps.empty())
		return ret + " function " + chain.target + "(" + params + ") { " + retKw + inner + "( " + args + " ) } ";
	const size_t n = chain.wraps.size();
	for (size_t i = 0; i < n; ++i)
	{
		const std::string self = i + 1 == n ? chain.target : chain.target + "__mw_" + std::to_string(i + 1);
		const std::string next = i == 0 ? inner : chain.target + "__mw_" + std::to_string(i);
		gen += ret + " function " + self + "(" + params + ") { " + retKw + chain.wraps[i] + "( " + next
			+ (args.empty() ? "" : ", " + args) + " ) } ";
	}
	return gen;
}

bool S30ModWraps_Rewrite(int nVmBit, const std::string& source, const char* pszSourceName, std::string& out)
{
	std::shared_ptr<const std::vector<WrapChain_t>> pChains = ModWraps_GetChains(nVmBit);
	const std::vector<WrapChain_t>& chains = *pChains;
	if (chains.empty() || source.empty() || source.size() > kMaxSourceBytes)
		return false;
	if (!pszSourceName)
		pszSourceName = "?";

	struct Edit_t { size_t pos; size_t eraseLen; std::string insert; };
	std::vector<Edit_t> edits;
	for (const WrapChain_t& chain : chains)
	{
		if (source.find(chain.target) == std::string::npos)
			continue;
		std::vector<WrapDef_t> defs;
		ModWraps_FindDefinitions(source, chain.target, defs, pszSourceName);
		if (defs.empty())
			continue;
		for (const WrapDef_t& def : defs)
		{
			edits.push_back({ def.namePos, chain.target.size(), chain.target + "__mw_base" });
			edits.push_back({ def.lineStart, 0, ModWraps_BuildChain(chain, def) });
		}
		std::string order;
		for (size_t i = chain.wraps.size(); i-- > 0;)
			order += chain.mods[i] + " > ";
		order += chain.replaceFn.empty() ? "base" : chain.replaceMod + " (replace)";
		S30Log("[MOD-WRAP] %s: '%s' in '%s' -> %s\n", ModWraps_VmName(nVmBit), chain.target.c_str(), pszSourceName, order.c_str());
	}
	if (edits.empty())
		return false;
	if (edits.size() > kMaxEditsPerFile)
	{
		S30Log("[MOD-WRAP] %s: '%s' has %zu wrap edits (max %zu); file left unwrapped\n", ModWraps_VmName(nVmBit), pszSourceName,
			edits.size(), kMaxEditsPerFile);
		return false;
	}
	std::stable_sort(edits.begin(), edits.end(), [](const Edit_t& a, const Edit_t& b) { return a.pos < b.pos; });
	out.clear();
	out.reserve(source.size() + 1024);
	size_t cursor = 0;
	for (const Edit_t& edit : edits)
	{
		if (edit.pos < cursor || edit.pos > source.size())
			continue;
		out.append(source, cursor, edit.pos - cursor);
		out += edit.insert;
		cursor = edit.pos + edit.eraseLen;
	}
	out.append(source, cursor, std::string::npos);
	return true;
}
