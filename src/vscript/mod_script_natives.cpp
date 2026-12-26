//=============================================================================//
//
// Purpose: ModJson/ModFile/ModHttp natives on the dedi SERVER VM.
//
//=============================================================================//
#include "core/stdafx.h"
#include "vscript/mod_script_natives.h"

#if !defined(CLIENT_DLL)

#include <cmath>
#include <string>
#include <vector>
#include "game/shared/vscript_gamedll_defs.h"
#include "vscript/languages/squirrel_re/vsquirrel.h"
#include "vscript/languages/squirrel_re/include/sqstring.h"
#include "pluginsystem/mod_script_api.h"
#include "pluginsystem/modsystem.h"
#include "pluginsystem/pluginhost.h"
#include "tier1/convar.h"
#include "tier1/cvar.h"
#include "tier1/cmd.h"
#include "common/callback.h"
#include "engine/server/vengineserver_impl.h"
#include "game/server/player.h"
#include "game/server/vscript_server_natives.h"
#include "game/server/script_error_guard.h"
#include "game/server/flowstate_chat.h"
#include "vscript/script_convar_guard.h"

struct ModScriptResolved_t
{
	std::string nameSpace;
	std::vector<std::string> hosts;
};

static ModScriptHub s_hub;

static bool ResolveMod(const std::string& id, ModScriptResolved_t& out)
{
	out.nameSpace.clear();
	out.hosts.clear();
	if (id.empty() || id.size() > 128 || !ModSystem() || !ModSystem()->IsEnabled())
		return false;
	ModSystem()->LockModList();
	FOR_EACH_VEC(ModSystem()->GetResolvedModList(), i)
	{
		const CModSystem::ModInstance_t* const mod = ModSystem()->GetResolvedModList()[i];
		if (!mod || !mod->IsEnabled())
			continue;
		if (_stricmp(mod->id.String(), id.c_str()) != 0)
			continue;
		out.nameSpace = mod->nameSpace.String();
		FOR_EACH_VEC(mod->httpHosts, h)
			out.hosts.push_back(mod->httpHosts[h].String());
		break;
	}
	ModSystem()->UnlockModList();
	if (out.nameSpace.empty())
		return false;
	for (char c : out.nameSpace)
	{
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

static bool ArgStr(HSQUIRRELVM v, SQInteger idx, std::string& out, size_t nMax)
{
	out.clear();
	const SQChar* psz = nullptr;
	if (sq_getstring(v, idx, &psz) != SQ_OK || !psz)
		return false;
	const SQString* const str = reinterpret_cast<const SQString*>(reinterpret_cast<const uint8_t*>(psz) - offsetof(SQString, _val));
	const SQInteger nLen = str->_len;
	if (nLen < 0 || static_cast<size_t>(nLen) > nMax)
		return false;
	out.assign(psz, static_cast<size_t>(nLen));
	return !ModScript_HasNul(out.data(), out.size());
}

static bool ArgInt(HSQUIRRELVM v, SQInteger idx, int32_t& out)
{
	SQInteger n = 0;
	if (sq_getinteger(v, idx, &n) != SQ_OK)
		return false;
	if (n < (-2147483647LL - 1) || n > 2147483647LL)
		return false;
	out = static_cast<int32_t>(n);
	return true;
}

static bool ArgFloat(HSQUIRRELVM v, SQInteger idx, float& out)
{
	SQFloat f = 0;
	if (sq_getfloat(v, idx, &f) != SQ_OK)
		return false;
	const double d = static_cast<double>(f);
	if (!(d == d) || d > 3.402823466e38 || d < -3.402823466e38)
		return false;
	out = static_cast<float>(f);
	return true;
}

static bool ArgBool(HSQUIRRELVM v, SQInteger idx, bool& out)
{
	SQBool b = 0;
	if (sq_getbool(v, idx, &b) != SQ_OK)
		return false;
	out = b != 0;
	return true;
}

static bool ArgMod(HSQUIRRELVM v, SQInteger idx, ModScriptResolved_t& out)
{
	std::string id;
	if (!ArgStr(v, idx, id, 128) || id.empty())
		return false;
	return ResolveMod(id, out);
}

static bool ArgEnough(HSQUIRRELVM v, SQInteger nArgs)
{
	return sq_gettop(v) >= nArgs + 1;
}

static wchar_t* ModRoot(const std::string& nameSpace, std::wstring& out)
{
	const wchar_t* const root = PluginHost_Root();
	if (!root || !root[0])
		return nullptr;
	out.reserve(wcslen(root) + 32 + nameSpace.size());
	out.assign(root);
	out += L"\\platform\\mod_data\\";
	for (char c : nameSpace)
		out.push_back(static_cast<wchar_t>(c));
	return &out[0];
}

//-----------------------------------------------------------------------------
// JSON
//-----------------------------------------------------------------------------
static SQRESULT Native_JsonParse(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	std::string text;
	if (!ArgEnough(v, 2) || !ArgMod(v, 2, mod) || !ArgStr(v, 3, text, MODSCRIPT_JSON_TEXT_MAX))
	{
		sq_pushinteger(v, 0);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	sq_pushinteger(v, s_hub.JsonParse(mod.nameSpace, text.data(), text.size()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonNew(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	if (!ArgEnough(v, 1) || !ArgMod(v, 2, mod))
	{
		sq_pushinteger(v, 0);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	sq_pushinteger(v, s_hub.JsonNew(mod.nameSpace));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonFree(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgInt(v, 3, handle))
		s_hub.JsonFree(mod.nameSpace, handle);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static bool JsonArgs(HSQUIRRELVM v, SQInteger nArgs, ModScriptResolved_t& mod, int32_t& handle, std::string& path)
{
	return ArgEnough(v, nArgs) && ArgMod(v, 2, mod) && ArgInt(v, 3, handle) && ArgStr(v, 4, path, MODSCRIPT_JSON_PATH_MAX);
}

static SQRESULT Native_JsonType(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	if (!JsonArgs(v, 3, mod, handle, path))
	{
		sq_pushstring(v, "", 0);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	const std::string type = s_hub.JsonType(mod.nameSpace, handle, path);
	sq_pushstring(v, type.c_str(), static_cast<SQInteger>(type.size()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonSize(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	if (!JsonArgs(v, 3, mod, handle, path))
	{
		sq_pushinteger(v, 0);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	sq_pushinteger(v, s_hub.JsonSize(mod.nameSpace, handle, path));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonKeys(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	std::vector<std::string> keys;
	if (JsonArgs(v, 3, mod, handle, path))
		s_hub.JsonKeys(mod.nameSpace, handle, path, keys);
	sq_newarray(v, 0);
	for (const std::string& k : keys)
	{
		sq_pushstring(v, k.c_str(), static_cast<SQInteger>(k.size()));
		sq_arrayappend(v, -2);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonGetInt(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	int32_t def = 0;
	int32_t out = 0;
	if (!JsonArgs(v, 4, mod, handle, path) || !ArgInt(v, 5, def))
		def = 0;
	else if (!s_hub.JsonGetInt(mod.nameSpace, handle, path, out))
		out = def;
	sq_pushinteger(v, out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonGetFloat(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	float def = 0.f;
	float out = 0.f;
	if (!JsonArgs(v, 4, mod, handle, path) || !ArgFloat(v, 5, def))
		def = 0.f;
	else if (!s_hub.JsonGetFloat(mod.nameSpace, handle, path, out))
		out = def;
	sq_pushfloat(v, out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonGetBool(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	bool def = false;
	bool out = false;
	if (!JsonArgs(v, 4, mod, handle, path) || !ArgBool(v, 5, def))
		def = false;
	else if (!s_hub.JsonGetBool(mod.nameSpace, handle, path, out))
		out = def;
	sq_pushbool(v, out);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonGetString(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	std::string def;
	std::string out;
	if (!JsonArgs(v, 4, mod, handle, path) || !ArgStr(v, 5, def, MODSCRIPT_JSON_TEXT_MAX))
		def.clear();
	else if (!s_hub.JsonGetString(mod.nameSpace, handle, path, out))
		out = def;
	sq_pushstring(v, out.c_str(), static_cast<SQInteger>(out.size()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonSetInt(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	int32_t value = 0;
	const bool ok = JsonArgs(v, 4, mod, handle, path) && ArgInt(v, 5, value)
		&& s_hub.JsonSetInt(mod.nameSpace, handle, path, value);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonSetFloat(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	float value = 0.f;
	const bool ok = JsonArgs(v, 4, mod, handle, path) && ArgFloat(v, 5, value)
		&& s_hub.JsonSetFloat(mod.nameSpace, handle, path, value);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonSetBool(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	bool value = false;
	const bool ok = JsonArgs(v, 4, mod, handle, path) && ArgBool(v, 5, value)
		&& s_hub.JsonSetBool(mod.nameSpace, handle, path, value);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonSetString(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	std::string value;
	const bool ok = JsonArgs(v, 4, mod, handle, path) && ArgStr(v, 5, value, MODSCRIPT_JSON_SIZE_MAX)
		&& s_hub.JsonSetString(mod.nameSpace, handle, path, value);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonSetObject(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	const bool ok = JsonArgs(v, 3, mod, handle, path) && s_hub.JsonSetObject(mod.nameSpace, handle, path);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonSetArray(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	const bool ok = JsonArgs(v, 3, mod, handle, path) && s_hub.JsonSetArray(mod.nameSpace, handle, path);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonAppendInt(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	int32_t value = 0;
	const bool ok = JsonArgs(v, 4, mod, handle, path) && ArgInt(v, 5, value)
		&& s_hub.JsonAppendInt(mod.nameSpace, handle, path, value);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonAppendFloat(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	float value = 0.f;
	const bool ok = JsonArgs(v, 4, mod, handle, path) && ArgFloat(v, 5, value)
		&& s_hub.JsonAppendFloat(mod.nameSpace, handle, path, value);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonAppendBool(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	bool value = false;
	const bool ok = JsonArgs(v, 4, mod, handle, path) && ArgBool(v, 5, value)
		&& s_hub.JsonAppendBool(mod.nameSpace, handle, path, value);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonAppendString(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	std::string value;
	const bool ok = JsonArgs(v, 4, mod, handle, path) && ArgStr(v, 5, value, MODSCRIPT_JSON_SIZE_MAX)
		&& s_hub.JsonAppendString(mod.nameSpace, handle, path, value);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonAppendObject(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	const bool ok = JsonArgs(v, 3, mod, handle, path) && s_hub.JsonAppendObject(mod.nameSpace, handle, path);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonAppendArray(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	const bool ok = JsonArgs(v, 3, mod, handle, path) && s_hub.JsonAppendArray(mod.nameSpace, handle, path);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonRemove(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string path;
	const bool ok = JsonArgs(v, 3, mod, handle, path) && s_hub.JsonRemove(mod.nameSpace, handle, path);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonStringify(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t handle = 0;
	std::string out;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgInt(v, 3, handle))
		out = s_hub.JsonStringify(mod.nameSpace, handle);
	sq_pushstring(v, out.c_str(), static_cast<SQInteger>(out.size()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Files
//-----------------------------------------------------------------------------
static SQRESULT Native_FileRead(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	std::string path;
	std::string out;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgStr(v, 3, path, MODSCRIPT_FILE_PATH_MAX))
	{
		std::wstring root;
		wchar_t* const pRoot = ModRoot(mod.nameSpace, root);
		if (pRoot && wcslen(pRoot) < MAX_PATH)
		{
			const int32_t size = ModFiles_Size(pRoot, path.c_str(), static_cast<uint32_t>(path.size()));
			if (size > 0)
			{
				std::vector<char> buf(static_cast<size_t>(size) + 1);
				const int32_t got = ModFiles_Read(pRoot, path.c_str(), static_cast<uint32_t>(path.size()),
					buf.data(), static_cast<uint32_t>(buf.size()));
				if (got >= 0)
					out.assign(buf.data(), static_cast<size_t>(got));
			}
		}
	}
	sq_pushstring(v, out.c_str(), static_cast<SQInteger>(out.size()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_FileWrite(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	std::string path;
	std::string data;
	bool ok = false;
	if (ArgEnough(v, 3) && ArgMod(v, 2, mod) && ArgStr(v, 3, path, MODSCRIPT_FILE_PATH_MAX)
		&& ArgStr(v, 4, data, MODSCRIPT_FILE_MAX))
	{
		std::wstring root;
		wchar_t* const pRoot = ModRoot(mod.nameSpace, root);
		if (pRoot && wcslen(pRoot) < MAX_PATH)
		{
			ModFileQuota_t* const quota = s_hub.FileQuota(mod.nameSpace, pRoot);
			ok = ModFiles_Write(pRoot, quota, path.c_str(), static_cast<uint32_t>(path.size()),
				data.data(), static_cast<uint32_t>(data.size())) == CAFE_OK;
		}
	}
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_FileDelete(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	std::string path;
	bool ok = false;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgStr(v, 3, path, MODSCRIPT_FILE_PATH_MAX))
	{
		std::wstring root;
		wchar_t* const pRoot = ModRoot(mod.nameSpace, root);
		if (pRoot && wcslen(pRoot) < MAX_PATH)
		{
			ModFileQuota_t* const quota = s_hub.FileQuota(mod.nameSpace, pRoot);
			ok = ModFiles_Delete(pRoot, quota, path.c_str(), static_cast<uint32_t>(path.size())) == CAFE_OK;
		}
	}
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_FileExists(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	std::string path;
	bool ok = false;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgStr(v, 3, path, MODSCRIPT_FILE_PATH_MAX))
	{
		std::wstring root;
		wchar_t* const pRoot = ModRoot(mod.nameSpace, root);
		if (pRoot && wcslen(pRoot) < MAX_PATH)
			ok = ModFiles_Size(pRoot, path.c_str(), static_cast<uint32_t>(path.size())) >= 0;
	}
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_FileList(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	std::string dir;
	std::string names;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgStr(v, 3, dir, MODSCRIPT_FILE_PATH_MAX))
	{
		std::wstring root;
		wchar_t* const pRoot = ModRoot(mod.nameSpace, root);
		if (pRoot && wcslen(pRoot) < MAX_PATH)
		{
			std::vector<char> buf(128 * 1024);
			const int32_t got = ModFiles_List(pRoot, dir.c_str(), static_cast<uint32_t>(dir.size()), buf.data(),
				static_cast<uint32_t>(buf.size()));
			if (got > 0)
				names.assign(buf.data(), static_cast<size_t>(got));
		}
	}
	sq_newarray(v, 0);
	size_t pos = 0;
	while (pos < names.size())
	{
		const size_t n = strnlen(names.data() + pos, names.size() - pos);
		if (n == 0)
			break;
		sq_pushstring(v, names.data() + pos, static_cast<SQInteger>(n));
		sq_arrayappend(v, -2);
		pos += n + 1;
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// HTTP
//-----------------------------------------------------------------------------
static std::string HttpKey(const ModScriptResolved_t& mod)
{
	return std::string("sv:") + mod.nameSpace;
}

static SQRESULT Native_HttpRequest(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	std::string method;
	std::string url;
	std::string body;
	std::string headers;
	int32_t methodId = -1;
	if (ArgEnough(v, 5) && ArgMod(v, 2, mod) && ArgStr(v, 3, method, 16) && ArgStr(v, 4, url, MODSCRIPT_HTTP_URL_MAX)
		&& ArgStr(v, 5, body, MODSCRIPT_HTTP_REQ_MAX) && ArgStr(v, 6, headers, MODSCRIPT_HTTP_HEADER_TEXT_MAX))
	{
		if (_stricmp(method.c_str(), "GET") == 0)
			methodId = 0;
		else if (_stricmp(method.c_str(), "POST") == 0)
			methodId = 1;
	}
	if (methodId < 0 || mod.hosts.empty())
	{
		sq_pushinteger(v, 0);
		SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
	}
	std::vector<const char*> hostPtrs;
	for (const std::string& h : mod.hosts)
		hostPtrs.push_back(h.c_str());
	const std::string key = HttpKey(mod);
	int32_t req = PluginHost_ModHttpRequest(key.c_str(), hostPtrs.data(), static_cast<int>(hostPtrs.size()), methodId,
		url.data(), static_cast<uint32_t>(url.size()), body.data(), static_cast<uint32_t>(body.size()),
		headers.data(), static_cast<uint32_t>(headers.size()));
	if (req <= 0)
		req = 0;
	sq_pushinteger(v, req);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_HttpStatus(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t req = 0;
	int32_t status = 0;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgInt(v, 3, req))
		status = PluginHost_ModHttpStatus(HttpKey(mod).c_str(), req);
	sq_pushinteger(v, status);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_HttpBody(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t req = 0;
	std::string out;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgInt(v, 3, req))
	{
		uint32_t len = 0;
		const uint8_t* const body = PluginHost_ModHttpBody(HttpKey(mod).c_str(), req, &len);
		if (body && len)
			out.assign(reinterpret_cast<const char*>(body), len);
	}
	sq_pushstring(v, out.c_str(), static_cast<SQInteger>(out.size()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_HttpFree(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t req = 0;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgInt(v, 3, req))
		PluginHost_ModHttpFree(HttpKey(mod).c_str(), req);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// JSON token stream and quoting
//-----------------------------------------------------------------------------
static SQRESULT Native_JsonTokenOpen(HSQUIRRELVM v)
{
	std::string text;
	int handle = 0;
	if (ArgEnough(v, 1) && ArgStr(v, 2, text, MODSCRIPT_JSON_TEXT_MAX))
		handle = s_hub.JsonTokenOpen(text.data(), text.size());
	sq_pushinteger(v, handle);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonTokenNext(HSQUIRRELVM v)
{
	int32_t handle = 0;
	std::vector<std::string> tokens;
	if (ArgEnough(v, 1) && ArgInt(v, 2, handle))
		s_hub.JsonTokenNext(handle, tokens);
	sq_newarray(v, 0);
	for (const std::string& tok : tokens)
	{
		sq_pushstring(v, tok.c_str(), static_cast<SQInteger>(tok.size()));
		sq_arrayappend(v, -2);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonTokenClose(HSQUIRRELVM v)
{
	int32_t handle = 0;
	if (ArgEnough(v, 1) && ArgInt(v, 2, handle))
		s_hub.JsonTokenClose(handle);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_JsonQuote(HSQUIRRELVM v)
{
	std::string text;
	std::string out;
	if (ArgEnough(v, 1) && ArgStr(v, 2, text, MODSCRIPT_JSON_TEXT_MAX))
		out = ModScript_JsonQuote(text.data(), text.size());
	sq_pushstring(v, out.c_str(), static_cast<SQInteger>(out.size()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Files
//-----------------------------------------------------------------------------
static SQRESULT Native_FileSize(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	std::string path;
	int32_t size = -1;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgStr(v, 3, path, MODSCRIPT_FILE_PATH_MAX))
	{
		std::wstring root;
		wchar_t* const pRoot = ModRoot(mod.nameSpace, root);
		if (pRoot && wcslen(pRoot) < MAX_PATH)
		{
			const int32_t got = ModFiles_Size(pRoot, path.c_str(), static_cast<uint32_t>(path.size()));
			if (got >= 0)
				size = got;
		}
	}
	sq_pushinteger(v, size);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_FileIsFolder(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	std::string path;
	bool ok = false;
	if (ArgEnough(v, 2) && ArgMod(v, 2, mod) && ArgStr(v, 3, path, MODSCRIPT_FILE_PATH_MAX))
	{
		std::wstring root;
		wchar_t* const pRoot = ModRoot(mod.nameSpace, root);
		if (pRoot && wcslen(pRoot) < MAX_PATH)
			ok = ModFiles_IsFolder(pRoot, path.c_str(), static_cast<uint32_t>(path.size()));
	}
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_FileSpaceRemaining(HSQUIRRELVM v)
{
	ModScriptResolved_t mod;
	int32_t left = -1;
	if (ArgEnough(v, 1) && ArgMod(v, 2, mod))
	{
		std::wstring root;
		wchar_t* const pRoot = ModRoot(mod.nameSpace, root);
		if (pRoot && wcslen(pRoot) < MAX_PATH)
			left = ModFiles_SpaceRemaining(s_hub.FileQuota(mod.nameSpace, pRoot));
	}
	sq_pushinteger(v, left);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_ModsEpoch(HSQUIRRELVM v)
{
	(void)v;
	sq_pushinteger(v, static_cast<SQInteger>(ModSystem_ModListEpoch()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_Log(HSQUIRRELVM v)
{
	std::string text;
	if (ArgEnough(v, 1) && ArgStr(v, 2, text, 1024))
		Msg(eDLL_T::ENGINE, "[FLOWSTATE] %s\n", text.c_str());
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Console commands from script
//-----------------------------------------------------------------------------
static ModScriptConHub s_conHub;
static HSCRIPT s_hConFunc = nullptr;
static HSQUIRRELVM s_hConVM = nullptr;
static std::vector<char*> s_conStrings;
static std::vector<void*> s_conObjects;

static char* ConDup(const std::string& s)
{
	char* const p = static_cast<char*>(malloc(s.size() + 1));
	if (!p)
		return nullptr;
	memcpy(p, s.c_str(), s.size() + 1);
	s_conStrings.push_back(p);
	return p;
}

class ModConThunk : public ICommandCallback
{
public:
	explicit ModConThunk(const std::string& n) : name(n) { }
	virtual void CommandCallback(const CCommand& command) override;

	std::string name;
};

void ModConThunk::CommandCallback(const CCommand& command)
{
	if (g_nCommandClientIndex && *g_nCommandClientIndex >= 0)
	{
		static uint32_t s_nRefused = 0;
		if (++s_nRefused <= 8 || (s_nRefused % 500) == 0)
			Warning(eDLL_T::SERVER, "[FLOWSTATE] console command %s refused: not server console or RCON\n", name.c_str());
		return;
	}
	const int argc = command.ArgC();
	if (argc < 1)
		return;
	const int nArgs = argc - 1;
	if (nArgs > MODSCRIPT_CON_MAX_ARGS)
	{
		Warning(eDLL_T::SERVER, "[FLOWSTATE] console command %s dropped: more than %d args\n", name.c_str(), MODSCRIPT_CON_MAX_ARGS);
		return;
	}
	std::vector<std::string> args;
	args.reserve(static_cast<size_t>(nArgs));
	size_t nBytes = name.size();
	for (int i = 1; i < argc; ++i)
	{
		const char* const a = command.Arg(i);
		const char* const psz = a ? a : "";
		nBytes += 1 + strlen(psz);
		if (nBytes > MODSCRIPT_CON_MAX_LINE)
		{
			Warning(eDLL_T::SERVER, "[FLOWSTATE] console command %s dropped: line over %d bytes\n", name.c_str(), MODSCRIPT_CON_MAX_LINE);
			return;
		}
		args.emplace_back(psz);
	}
	if (!s_conHub.Queue(name, args))
		Warning(eDLL_T::SERVER, "[FLOWSTATE] console command %s dropped: queue full\n", name.c_str());
}

static SQRESULT Native_ConCommandRegister(HSQUIRRELVM v)
{
	std::string name;
	std::string help;
	bool ok = false;
	if (ArgEnough(v, 2) && ArgStr(v, 2, name, MODSCRIPT_CON_KEY_MAX) && ArgStr(v, 3, help, MODSCRIPT_CON_HELP_MAX))
	{
		const char* pszWhy = nullptr;
		if (!ModScript_ConNameOk(name.c_str(), name.size()))
			pszWhy = "name must be [a-z][a-z0-9_]{2,63}";
		else if (ScriptConVarGuard_IsSecret(name.c_str()) || ScriptConVarGuard_IsWriteLocked(name.c_str()))
			pszWhy = "protected name";
		else if (!s_conHub.IsOwned(name) && (!g_pCVar || g_pCVar->FindCommandBase(name.c_str()) != nullptr
			|| PluginHost_OwnsCommandName(name.c_str())))
			pszWhy = "name already taken by an engine, SDK or plugin command or convar";
		if (pszWhy)
		{
			Warning(eDLL_T::SERVER, "[FLOWSTATE] concommand %s refused: %s\n", name.c_str(), pszWhy);
		}
		else
		{
			const int nReg = s_conHub.Register(0, name);
			if (!nReg)
			{
				Warning(eDLL_T::SERVER, "[FLOWSTATE] concommand %s refused: already registered in this VM or more than %d names\n",
					name.c_str(), MODSCRIPT_CON_MAX_NAMES);
			}
			else if (nReg == 1)
			{
				ok = true;
			}
			else
			{
				char* const pName = ConDup(name);
				char* const pHelp = ConDup(help);
				ModConThunk* const pThunk = new (std::nothrow) ModConThunk(name);
				if (pName && pHelp && pThunk)
				{
					ConCommand* const pCmd = new (std::nothrow) ConCommand(pName, reinterpret_cast<ICommandCallback*>(pThunk), pHelp,
						FCVAR_RELEASE);
					if (pCmd && g_pCVar && g_pCVar->FindCommandBase(name.c_str()) != nullptr)
					{
						s_conObjects.push_back(pThunk);
						s_conObjects.push_back(pCmd);
						ok = true;
					}
				}
				if (!ok)
				{
					s_conHub.Forget(0, name);
					Warning(eDLL_T::SERVER, "[FLOWSTATE] concommand %s refused: engine registration failed\n", name.c_str());
				}
			}
		}
	}
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_ConCommandArgs(HSQUIRRELVM v)
{
	(void)v;
	const std::vector<std::string> args = s_conHub.Staged(0);
	sq_newarray(v, 0);
	for (const std::string& a : args)
	{
		sq_pushstring(v, a.c_str(), static_cast<SQInteger>(a.size()));
		sq_arrayappend(v, -2);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static void ConCommand_PrintUnavailable(const std::string& name)
{
	Msg(eDLL_T::ENGINE, "%s is not available right now\n", name.c_str());
}

static HSCRIPT ConCommand_Callback(void)
{
	if (!g_pServerScript)
		return nullptr;
	HSQUIRRELVM const vm = g_pServerScript->GetVM();
	if (!vm)
		return nullptr;
	if (s_hConVM != vm)
	{
		s_hConVM = vm;
		s_hConFunc = nullptr;
	}
	if (!s_hConFunc)
		s_hConFunc = g_pServerScript->FindFunction("CodeCallback_Flowstate_ConCommand", nullptr, nullptr);
	return s_hConFunc;
}

void ModScriptNatives_DrainServer(void)
{
	if (!g_pServerScript)
		return;
	ModScriptConLine_t line;
	// A command may queue itself again; that one runs next frame.
	for (size_t nLeft = s_conHub.QueuedCount(); nLeft && s_conHub.Pop(line); --nLeft)
	{
		if (!s_conHub.VmHas(0, line.name))
		{
			ConCommand_PrintUnavailable(line.name);
			continue;
		}
		HSCRIPT const hFunc = ConCommand_Callback();
		if (!hFunc)
		{
			ConCommand_PrintUnavailable(line.name);
			continue;
		}
		s_conHub.SetStaged(0, line.args);
		ScriptVariant_t arg(line.name.c_str());
		ScriptErrorGuard_Execute(hFunc, &arg, 1, nullptr, "CodeCallback_Flowstate_ConCommand");
		s_conHub.ClearStaged(0);
	}
}

//-----------------------------------------------------------------------------
// Server helpers
//-----------------------------------------------------------------------------
static bool ArgKey(HSQUIRRELVM v, SQInteger idx, std::string& key)
{
	if (!ArgStr(v, idx, key, 64) || key.empty())
		return false;
	for (const char c : key)
	{
		if (static_cast<unsigned char>(c) < 0x21 || static_cast<unsigned char>(c) > 0x7e)
			return false;
	}
	return true;
}

static bool ContainsCI(const std::string& s, const char* needle)
{
	std::string low = s;
	for (char& c : low)
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
	std::string n = needle;
	for (char& c : n)
		if (c >= 'A' && c <= 'Z')
			c = static_cast<char>(c - 'A' + 'a');
	return low.find(n) != std::string::npos;
}

static bool UserInfoKeyRefused(const std::string& key)
{
	if (ScriptConVarGuard_IsSecret(key.c_str()))
		return true;
	return ContainsCI(key, "password") || ContainsCI(key, "token") || ContainsCI(key, "auth")
		|| ContainsCI(key, "key") || ContainsCI(key, "secret");
}

static bool UserInfoValue(HSQUIRRELVM v, std::string& value)
{
	value.clear();
	std::string key;
	if (!ArgKey(v, 3, key))
		return false;
	if (UserInfoKeyRefused(key))
	{
		static uint32_t s_nSecretRefused = 0;
		if (++s_nSecretRefused <= 8 || (s_nSecretRefused % 500) == 0)
			Warning(eDLL_T::SERVER, "[FLOWSTATE] userinfo refused secret key '%s'\n", key.c_str());
		return false;
	}
	void* const pRaw = ServerScript_EntityPtrFromStackIdx(v, 2);
	if (!pRaw || !ServerScript_EntityIsPlayer(pRaw))
		return false;
	CPlayer* const pPlayer = reinterpret_cast<CPlayer*>(pRaw);
	if (!pPlayer->IsConnected() || pPlayer->IsBot())
		return false;
	if (!g_pEngineServer)
		return false;
	const edict_t ed = pPlayer->GetEdict();
	if (!ed)
		return false;
	const char* const raw = g_pEngineServer->GetClientConVarValue(static_cast<int>(ed), key.c_str());
	if (!raw)
		return false;
	const size_t n = strnlen(raw, 257);
	value.assign(raw, n > 256 ? 256 : n);
	return true;
}

static SQRESULT Native_UserInfoString(HSQUIRRELVM v)
{
	std::string def;
	std::string value;
	if (!ArgEnough(v, 3) || !ArgStr(v, 4, def, 1024))
		def.clear();
	if (!ArgEnough(v, 3) || !UserInfoValue(v, value))
		value = def;
	sq_pushstring(v, value.c_str(), static_cast<SQInteger>(value.size()));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static void TrimText(const std::string& in, std::string& out)
{
	size_t b = 0;
	size_t e = in.size();
	while (b < e && (in[b] == ' ' || in[b] == '\t'))
		++b;
	while (e > b && (in[e - 1] == ' ' || in[e - 1] == '\t'))
		--e;
	out.assign(in, b, e - b);
}

static bool ParseDoubleFull(const std::string& text, double& out)
{
	if (text.empty())
		return false;
	char* end = nullptr;
	const double d = strtod(text.c_str(), &end);
	if (end == text.c_str() || *end != '\0' || !std::isfinite(d))
		return false;
	out = d;
	return true;
}

static SQRESULT Native_UserInfoInt(HSQUIRRELVM v)
{
	int32_t def = 0;
	if (!ArgEnough(v, 3) || !ArgInt(v, 4, def))
		def = 0;
	int32_t outVal = def;
	std::string value;
	if (ArgEnough(v, 3) && UserInfoValue(v, value))
	{
		std::string t;
		TrimText(value, t);
		double d = 0;
		if (ParseDoubleFull(t, d) && d >= -2147483648.0 && d <= 2147483647.0)
			outVal = static_cast<int32_t>(d);
	}
	sq_pushinteger(v, outVal);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_UserInfoFloat(HSQUIRRELVM v)
{
	float def = 0.f;
	if (!ArgEnough(v, 3) || !ArgFloat(v, 4, def))
		def = 0.f;
	float outVal = def;
	std::string value;
	if (ArgEnough(v, 3) && UserInfoValue(v, value))
	{
		std::string t;
		TrimText(value, t);
		double d = 0;
		if (ParseDoubleFull(t, d) && d >= -3.402823466e38 && d <= 3.402823466e38)
			outVal = static_cast<float>(d);
	}
	sq_pushfloat(v, outVal);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_UserInfoBool(HSQUIRRELVM v)
{
	bool def = false;
	if (!ArgEnough(v, 3) || !ArgBool(v, 4, def))
		def = false;
	bool outVal = def;
	std::string value;
	if (ArgEnough(v, 3) && UserInfoValue(v, value))
	{
		std::string t;
		TrimText(value, t);
		std::string low = t;
		for (char& c : low)
			if (c >= 'A' && c <= 'Z')
				c = static_cast<char>(c - 'A' + 'a');
		if (low == "true" || low == "yes")
			outVal = true;
		else if (low == "false" || low == "no")
			outVal = false;
		else
		{
			double d = 0;
			if (ParseDoubleFull(t, d))
				outVal = d != 0.0;
		}
	}
	sq_pushbool(v, outVal);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_IsDedicated(HSQUIRRELVM v)
{
	(void)v;
	sq_pushbool(v, ServerScript_IsDedicatedRuntime() ? true : false);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Chat and server-driven UI natives
//-----------------------------------------------------------------------------
static CPlayer* ChatPlayerArg(HSQUIRRELVM v, SQInteger idx)
{
	void* const pRaw = ServerScript_EntityPtrFromStackIdx(v, idx);
	if (!pRaw || !ServerScript_EntityIsPlayer(pRaw))
		return nullptr;
	return reinterpret_cast<CPlayer*>(pRaw);
}

static void ArgColorOrWhite(HSQUIRRELVM v, SQInteger idx, int& r, int& g, int& b)
{
	r = g = b = 255;
	const SQVector3D* pVec = nullptr;
	if (SQ_FAILED(sq_getvector(v, idx, &pVec)) || !pVec)
		return;
	if (!std::isfinite(pVec->x) || !std::isfinite(pVec->y) || !std::isfinite(pVec->z))
		return;
	r = static_cast<int>(pVec->x + (pVec->x >= 0 ? 0.5f : -0.5f));
	g = static_cast<int>(pVec->y + (pVec->y >= 0 ? 0.5f : -0.5f));
	b = static_cast<int>(pVec->z + (pVec->z >= 0 ? 0.5f : -0.5f));
}

static SQRESULT Native_ChatRegisterCommand(HSQUIRRELVM v)
{
	std::string name;
	std::string help;
	bool ok = false;
	if (ArgEnough(v, 2) && ArgStr(v, 2, name, 64) && ArgStr(v, 3, help, 256))
		ok = FlowstateChat_RegisterCommand(name.c_str(), help.c_str());
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_ChatCommandArgs(HSQUIRRELVM v)
{
	(void)v;
	const std::vector<std::string> args = FlowstateChat_StagedArgs();
	sq_newarray(v, 0);
	for (const std::string& a : args)
	{
		sq_pushstring(v, a.c_str(), static_cast<SQInteger>(a.size()));
		sq_arrayappend(v, -2);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_ChatSetMessageHook(HSQUIRRELVM v)
{
	bool enabled = false;
	if (ArgEnough(v, 1) && ArgBool(v, 2, enabled))
		FlowstateChat_SetMessageHook(enabled);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_ChatSetResult(HSQUIRRELVM v)
{
	bool blocked = false;
	std::string text;
	if (ArgEnough(v, 2) && ArgBool(v, 2, blocked) && ArgStr(v, 3, text, 16384))
		FlowstateChat_SetResult(blocked, text.data(), text.size());
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_ChatPrint(HSQUIRRELVM v)
{
	int r = 255, g = 255, b = 255;
	std::string text;
	CPlayer* const pPlayer = ArgEnough(v, 3) ? ChatPlayerArg(v, 2) : nullptr;
	bool ok = false;
	if (pPlayer && ArgStr(v, 3, text, 1024))
	{
		ArgColorOrWhite(v, 4, r, g, b);
		ok = FlowstateChat_PrintToPlayer(pPlayer, text.c_str(), r, g, b);
	}
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_ChatBroadcast(HSQUIRRELVM v)
{
	int r = 255, g = 255, b = 255;
	std::string text;
	if (ArgEnough(v, 2) && ArgStr(v, 2, text, 1024))
	{
		ArgColorOrWhite(v, 3, r, g, b);
		FlowstateChat_Broadcast(text.c_str(), r, g, b);
	}
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_ChatSendAs(HSQUIRRELVM v)
{
	std::string text;
	bool isTeam = false;
	bool ok = false;
	CPlayer* const pSender = ArgEnough(v, 3) ? ChatPlayerArg(v, 2) : nullptr;
	if (pSender && ArgStr(v, 3, text, 1024) && ArgBool(v, 4, isTeam))
		ok = FlowstateChat_SendAs(pSender, text.c_str(), isTeam);
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_UiPlayerOk(HSQUIRRELVM v)
{
	CPlayer* const pPlayer = ArgEnough(v, 1) ? ChatPlayerArg(v, 2) : nullptr;
	sq_pushbool(v, pPlayer && FlowstateChat_PlayerCanReceiveUi(pPlayer));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_UiRateTake(HSQUIRRELVM v)
{
	CPlayer* const pPlayer = ArgEnough(v, 1) ? ChatPlayerArg(v, 2) : nullptr;
	sq_pushbool(v, pPlayer && FlowstateChat_UiRateTake(pPlayer));
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_UiNextPollId(HSQUIRRELVM v)
{
	sq_pushinteger(v, FlowstateChat_NextPollId());
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

static SQRESULT Native_ClientPrint(HSQUIRRELVM v)
{
	std::string text;
	bool ok = false;
	CPlayer* const pPlayer = ArgEnough(v, 2) ? ChatPlayerArg(v, 2) : nullptr;
	if (pPlayer && ArgStr(v, 3, text, 1024))
		ok = FlowstateChat_ClientPrint(pPlayer, text.c_str());
	sq_pushbool(v, ok);
	SCRIPT_CHECK_AND_RETURN(v, SQ_OK);
}

//-----------------------------------------------------------------------------
// Registration
//-----------------------------------------------------------------------------
struct ModScriptNative_t
{
	const char* name;
	const char* returnType;
	const char* params;
	SQRESULT (*fn)(HSQUIRRELVM);
};

static const ModScriptNative_t s_natives[] =
{
	{ "ModJson_Parse", "int", "string id, string text", Native_JsonParse },
	{ "ModJson_New", "int", "string id", Native_JsonNew },
	{ "ModJson_Free", "void", "string id, int handle", Native_JsonFree },
	{ "ModJson_Type", "string", "string id, int handle, string path", Native_JsonType },
	{ "ModJson_Size", "int", "string id, int handle, string path", Native_JsonSize },
	{ "ModJson_Keys", "array< string >", "string id, int handle, string path", Native_JsonKeys },
	{ "ModJson_GetInt", "int", "string id, int handle, string path, int defaultValue", Native_JsonGetInt },
	{ "ModJson_GetFloat", "float", "string id, int handle, string path, float defaultValue", Native_JsonGetFloat },
	{ "ModJson_GetBool", "bool", "string id, int handle, string path, bool defaultValue", Native_JsonGetBool },
	{ "ModJson_GetString", "string", "string id, int handle, string path, string defaultValue", Native_JsonGetString },
	{ "ModJson_SetInt", "bool", "string id, int handle, string path, int value", Native_JsonSetInt },
	{ "ModJson_SetFloat", "bool", "string id, int handle, string path, float value", Native_JsonSetFloat },
	{ "ModJson_SetBool", "bool", "string id, int handle, string path, bool value", Native_JsonSetBool },
	{ "ModJson_SetString", "bool", "string id, int handle, string path, string value", Native_JsonSetString },
	{ "ModJson_SetObject", "bool", "string id, int handle, string path", Native_JsonSetObject },
	{ "ModJson_SetArray", "bool", "string id, int handle, string path", Native_JsonSetArray },
	{ "ModJson_AppendInt", "bool", "string id, int handle, string path, int value", Native_JsonAppendInt },
	{ "ModJson_AppendFloat", "bool", "string id, int handle, string path, float value", Native_JsonAppendFloat },
	{ "ModJson_AppendBool", "bool", "string id, int handle, string path, bool value", Native_JsonAppendBool },
	{ "ModJson_AppendString", "bool", "string id, int handle, string path, string value", Native_JsonAppendString },
	{ "ModJson_AppendObject", "bool", "string id, int handle, string path", Native_JsonAppendObject },
	{ "ModJson_AppendArray", "bool", "string id, int handle, string path", Native_JsonAppendArray },
	{ "ModJson_Remove", "bool", "string id, int handle, string path", Native_JsonRemove },
	{ "ModJson_Stringify", "string", "string id, int handle", Native_JsonStringify },

	{ "ModFile_Read", "string", "string id, string path", Native_FileRead },
	{ "ModFile_Write", "bool", "string id, string path, string data", Native_FileWrite },
	{ "ModFile_Delete", "bool", "string id, string path", Native_FileDelete },
	{ "ModFile_Exists", "bool", "string id, string path", Native_FileExists },
	{ "ModFile_List", "array< string >", "string id, string path", Native_FileList },

	{ "ModHttp_Request", "int", "string id, string method, string url, string body, string headers", Native_HttpRequest },
	{ "ModHttp_Status", "int", "string id, int requestId", Native_HttpStatus },
	{ "ModHttp_Body", "string", "string id, int requestId", Native_HttpBody },
	{ "ModHttp_Free", "void", "string id, int requestId", Native_HttpFree },

	{ "_Flowstate_JsonOpen", "int", "string text", Native_JsonTokenOpen },
	{ "_Flowstate_JsonNext", "array< string >", "int handle", Native_JsonTokenNext },
	{ "_Flowstate_JsonClose", "void", "int handle", Native_JsonTokenClose },
	{ "_Flowstate_JsonQuote", "string", "string text", Native_JsonQuote },
	{ "_Flowstate_FileSize", "int", "string modId, string path", Native_FileSize },
	{ "_Flowstate_FileIsFolder", "bool", "string modId, string path", Native_FileIsFolder },
	{ "_Flowstate_FileSpaceRemaining", "int", "string modId", Native_FileSpaceRemaining },
	{ "_Flowstate_ModsEpoch", "int", "", Native_ModsEpoch },
	{ "_Flowstate_ConCommandRegister", "bool", "string name, string help", Native_ConCommandRegister },
	{ "_Flowstate_ConCommandArgs", "array< string >", "", Native_ConCommandArgs },
	{ "_Flowstate_Log", "void", "string text", Native_Log },
	{ "_Flowstate_UserInfoString", "string", "entity player, string key, string defaultValue", Native_UserInfoString },
	{ "_Flowstate_UserInfoInt", "int", "entity player, string key, int defaultValue", Native_UserInfoInt },
	{ "_Flowstate_UserInfoFloat", "float", "entity player, string key, float defaultValue", Native_UserInfoFloat },
	{ "_Flowstate_UserInfoBool", "bool", "entity player, string key, bool defaultValue", Native_UserInfoBool },
	{ "_Flowstate_IsDedicated", "bool", "", Native_IsDedicated },
	{ "_Flowstate_ChatRegisterCommand", "bool", "string name, string help", Native_ChatRegisterCommand },
	{ "_Flowstate_ChatCommandArgs", "array< string >", "", Native_ChatCommandArgs },
	{ "_Flowstate_ChatSetMessageHook", "void", "bool enabled", Native_ChatSetMessageHook },
	{ "_Flowstate_ChatSetResult", "void", "bool blocked, string text", Native_ChatSetResult },
	{ "_Flowstate_ChatPrint", "bool", "entity player, string text, vector color", Native_ChatPrint },
	{ "_Flowstate_ChatBroadcast", "void", "string text, vector color", Native_ChatBroadcast },
	{ "_Flowstate_ChatSendAs", "bool", "entity sender, string text, bool isTeam", Native_ChatSendAs },
	{ "_Flowstate_UiPlayerOk", "bool", "entity player", Native_UiPlayerOk },
	{ "_Flowstate_UiRateTake", "bool", "entity player", Native_UiRateTake },
	{ "_Flowstate_UiNextPollId", "int", "", Native_UiNextPollId },
	{ "_Flowstate_ClientPrint", "bool", "entity player, string text", Native_ClientPrint },
};

void ModScriptNatives_RegisterServer(CSquirrelVM* const s)
{
	if (!s)
		return;
	s_hub.Reset();
	s_conHub.ResetVm(0);
	s_hConFunc = nullptr;
	s_hConVM = nullptr;
	FlowstateChat_ResetVm();
	PluginHost_ModHttpResetPrefix("sv:");
	for (const ModScriptNative_t& n : s_natives)
	{
		Script_RegisterFuncNamed(s, n.name, n.name, "Mod script native", n.returnType, n.params, false, n.fn);
	}
}

#else // CLIENT_DLL

void ModScriptNatives_RegisterServer(CSquirrelVM* const s)
{
	(void)s;
}

void ModScriptNatives_DrainServer(void)
{
}

#endif // !CLIENT_DLL
