//=============================================================================//
//
// Purpose: ModJson/ModFile/ModHttp natives on the S30 CLIENT and UI VMs.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include "mods.h"
#include "script_natives.h"
#include "pluginsystem/mod_script_api.h"
#include "pluginsystem/pluginhost.h"
#include "mod_script_natives.h"
#include "pluginsystem/engine_mod_host.h"
#include "scripts_disk.h"
#include "convar_policy.h"
#include "sdk_commands.h"
#include "concommand.h"
#include "bridge_scriptremote.h"
#include "bridge_chat.h"
#include "s30_log.h"

static ModScriptHub s_hubs[3];
static ModScriptConHub s_conHub;

struct ModScriptResolved_t
{
	std::string nameSpace;
	std::vector<std::string> hosts;
};

static int VmCtx(HSQUIRRELVM_S30 v)
{
	if (!v)
		return 0;
	// A script thread has its own handle; the VM index at +0x14 is shared by all of them.
	const int nCtx = *(static_cast<const uint8_t*>(v) + 0x14);
	return S30Natives_VMHandle(nCtx) ? nCtx : 0;
}

static bool ResolveMod(const std::string& id, ModScriptResolved_t& out)
{
	out.nameSpace.clear();
	out.hosts.clear();
	if (id.empty() || id.size() > 128)
		return false;
	for (const S30Mod_t* pMod : S30Mods_Resolved())
	{
		if (!pMod || !pMod->enabled)
			continue;
		if (_stricmp(pMod->id.c_str(), id.c_str()) != 0)
			continue;
		out.nameSpace = pMod->nameSpace;
		out.hosts = pMod->httpHosts;
		break;
	}
	if (out.nameSpace.empty())
		return false;
	for (char c : out.nameSpace)
	{
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

static bool ArgStr(HSQUIRRELVM_S30 v, int nArg, std::string& out, size_t nMax)
{
	out.clear();
	const char* const psz = S30Sq_GetString(v, nArg);
	if (!psz)
		return false;
	const size_t nC = strnlen(psz, nMax + 1);
	if (nC > nMax)
		return false;
	out.assign(psz, nC);
	return true;
}

static bool ArgEnough(HSQUIRRELVM_S30 v, int nArgs)
{
	return S30Sq_ArgCount(v) >= nArgs;
}

static bool ArgMod(HSQUIRRELVM_S30 v, int nArg, ModScriptResolved_t& out)
{
	std::string id;
	if (!ArgStr(v, nArg, id, 128) || id.empty())
		return false;
	return ResolveMod(id, out);
}

static std::wstring ModRoot(const std::string& nameSpace)
{
	std::wstring root;
	const std::string& base = S30Mods_InstallRoot();
	root.reserve(base.size() + 32 + nameSpace.size());
	for (char c : base)
		root.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
	const char* const tail = "platform\\mod_data\\";
	for (const char* p = tail; *p; ++p)
		root.push_back(static_cast<wchar_t>(*p));
	for (char c : nameSpace)
		root.push_back(static_cast<wchar_t>(c));
	return root;
}

static int64_t RetBool(HSQUIRRELVM_S30 v, bool b)
{
	return S30Sq_ReturnBool(v, b);
}

static int64_t RetString(HSQUIRRELVM_S30 v, const std::string& s)
{
	return S30Sq_ReturnString(v, s.c_str());
}

//-----------------------------------------------------------------------------
// JSON
//-----------------------------------------------------------------------------
static int64_t Native_JsonParse(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string text;
	if (!ctx || !ArgEnough(v, 2) || !ArgMod(v, 1, mod) || !ArgStr(v, 2, text, MODSCRIPT_JSON_TEXT_MAX))
		return S30Sq_ReturnInt(v, 0);
	return S30Sq_ReturnInt(v, s_hubs[ctx].JsonParse(mod.nameSpace, text.data(), text.size()));
}

static int64_t Native_JsonNew(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	if (!ctx || !ArgEnough(v, 1) || !ArgMod(v, 1, mod))
		return S30Sq_ReturnInt(v, 0);
	return S30Sq_ReturnInt(v, s_hubs[ctx].JsonNew(mod.nameSpace));
}

static int64_t Native_JsonFree(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	if (ctx && ArgEnough(v, 2) && ArgMod(v, 1, mod))
		s_hubs[ctx].JsonFree(mod.nameSpace, S30Sq_GetInt(v, 2));
	return S30Sq_ReturnVoid(v);
}

static bool JsonArgs(HSQUIRRELVM_S30 v, int nArgs, int& ctx, ModScriptResolved_t& mod, int& handle, std::string& path)
{
	ctx = VmCtx(v);
	if (!ctx || !ArgEnough(v, nArgs) || !ArgMod(v, 1, mod) || !ArgStr(v, 3, path, MODSCRIPT_JSON_PATH_MAX))
		return false;
	handle = S30Sq_GetInt(v, 2);
	return true;
}

static int64_t Native_JsonType(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	if (!JsonArgs(v, 3, ctx, mod, handle, path))
		return RetString(v, "");
	return RetString(v, s_hubs[ctx].JsonType(mod.nameSpace, handle, path));
}

static int64_t Native_JsonSize(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	if (!JsonArgs(v, 3, ctx, mod, handle, path))
		return S30Sq_ReturnInt(v, 0);
	return S30Sq_ReturnInt(v, s_hubs[ctx].JsonSize(mod.nameSpace, handle, path));
}

static int64_t Native_JsonKeys(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	std::vector<std::string> keys;
	if (JsonArgs(v, 3, ctx, mod, handle, path))
		s_hubs[ctx].JsonKeys(mod.nameSpace, handle, path, keys);
	return S30Sq_ReturnStringArray(v, keys);
}

static int64_t Native_JsonGetInt(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	if (!JsonArgs(v, 4, ctx, mod, handle, path))
		return S30Sq_ReturnInt(v, 0);
	const int def = S30Sq_GetInt(v, 4);
	int32_t out = 0;
	if (!s_hubs[ctx].JsonGetInt(mod.nameSpace, handle, path, out))
		out = def;
	return S30Sq_ReturnInt(v, out);
}

static int64_t Native_JsonGetFloat(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	if (!JsonArgs(v, 4, ctx, mod, handle, path))
		return S30Sq_ReturnFloat(v, 0.f);
	const float def = S30Sq_GetFloat(v, 4);
	float out = 0.f;
	if (!s_hubs[ctx].JsonGetFloat(mod.nameSpace, handle, path, out))
		out = def;
	return S30Sq_ReturnFloat(v, out);
}

static int64_t Native_JsonGetBool(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	if (!JsonArgs(v, 4, ctx, mod, handle, path))
		return S30Sq_ReturnBool(v, false);
	const bool def = S30Sq_GetBool(v, 4);
	bool out = false;
	if (!s_hubs[ctx].JsonGetBool(mod.nameSpace, handle, path, out))
		out = def;
	return S30Sq_ReturnBool(v, out);
}

static int64_t Native_JsonGetString(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	std::string def;
	std::string out;
	if (!JsonArgs(v, 4, ctx, mod, handle, path) || !ArgStr(v, 4, def, MODSCRIPT_JSON_TEXT_MAX))
		return RetString(v, "");
	if (!s_hubs[ctx].JsonGetString(mod.nameSpace, handle, path, out))
		out = def;
	return RetString(v, out);
}

static int64_t Native_JsonSetInt(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 4, ctx, mod, handle, path);
	if (ok)
	{
		const int value = S30Sq_GetInt(v, 4);
		ok = s_hubs[ctx].JsonSetInt(mod.nameSpace, handle, path, value);
	}
	return RetBool(v, ok);
}

static int64_t Native_JsonSetFloat(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 4, ctx, mod, handle, path);
	if (ok)
	{
		const float value = S30Sq_GetFloat(v, 4);
		ok = s_hubs[ctx].JsonSetFloat(mod.nameSpace, handle, path, value);
	}
	return RetBool(v, ok);
}

static int64_t Native_JsonSetBool(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 4, ctx, mod, handle, path);
	if (ok)
		ok = s_hubs[ctx].JsonSetBool(mod.nameSpace, handle, path, S30Sq_GetBool(v, 4));
	return RetBool(v, ok);
}

static int64_t Native_JsonSetString(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	std::string value;
	bool ok = JsonArgs(v, 4, ctx, mod, handle, path) && ArgStr(v, 4, value, MODSCRIPT_JSON_SIZE_MAX);
	if (ok)
		ok = s_hubs[ctx].JsonSetString(mod.nameSpace, handle, path, value);
	return RetBool(v, ok);
}

static int64_t Native_JsonSetObject(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 3, ctx, mod, handle, path);
	if (ok)
		ok = s_hubs[ctx].JsonSetObject(mod.nameSpace, handle, path);
	return RetBool(v, ok);
}

static int64_t Native_JsonSetArray(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 3, ctx, mod, handle, path);
	if (ok)
		ok = s_hubs[ctx].JsonSetArray(mod.nameSpace, handle, path);
	return RetBool(v, ok);
}

static int64_t Native_JsonAppendInt(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 4, ctx, mod, handle, path);
	if (ok)
		ok = s_hubs[ctx].JsonAppendInt(mod.nameSpace, handle, path, S30Sq_GetInt(v, 4));
	return RetBool(v, ok);
}

static int64_t Native_JsonAppendFloat(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 4, ctx, mod, handle, path);
	if (ok)
		ok = s_hubs[ctx].JsonAppendFloat(mod.nameSpace, handle, path, S30Sq_GetFloat(v, 4));
	return RetBool(v, ok);
}

static int64_t Native_JsonAppendBool(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 4, ctx, mod, handle, path);
	if (ok)
		ok = s_hubs[ctx].JsonAppendBool(mod.nameSpace, handle, path, S30Sq_GetBool(v, 4));
	return RetBool(v, ok);
}

static int64_t Native_JsonAppendString(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	std::string value;
	bool ok = JsonArgs(v, 4, ctx, mod, handle, path) && ArgStr(v, 4, value, MODSCRIPT_JSON_SIZE_MAX);
	if (ok)
		ok = s_hubs[ctx].JsonAppendString(mod.nameSpace, handle, path, value);
	return RetBool(v, ok);
}

static int64_t Native_JsonAppendObject(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 3, ctx, mod, handle, path);
	if (ok)
		ok = s_hubs[ctx].JsonAppendObject(mod.nameSpace, handle, path);
	return RetBool(v, ok);
}

static int64_t Native_JsonAppendArray(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 3, ctx, mod, handle, path);
	if (ok)
		ok = s_hubs[ctx].JsonAppendArray(mod.nameSpace, handle, path);
	return RetBool(v, ok);
}

static int64_t Native_JsonRemove(HSQUIRRELVM_S30 v)
{
	int ctx = 0;
	ModScriptResolved_t mod;
	int handle = 0;
	std::string path;
	bool ok = JsonArgs(v, 3, ctx, mod, handle, path);
	if (ok)
		ok = s_hubs[ctx].JsonRemove(mod.nameSpace, handle, path);
	return RetBool(v, ok);
}

static int64_t Native_JsonStringify(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	if (!ctx || !ArgEnough(v, 2) || !ArgMod(v, 1, mod))
		return RetString(v, "");
	return RetString(v, s_hubs[ctx].JsonStringify(mod.nameSpace, S30Sq_GetInt(v, 2)));
}

//-----------------------------------------------------------------------------
// Files
//-----------------------------------------------------------------------------
static int64_t Native_FileRead(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string path;
	std::string out;
	if (ctx && ArgEnough(v, 2) && ArgMod(v, 1, mod) && ArgStr(v, 2, path, MODSCRIPT_FILE_PATH_MAX))
	{
		const std::wstring root = ModRoot(mod.nameSpace);
		if (root.size() < MAX_PATH)
		{
			const int32_t size = ModFiles_Size(root.c_str(), path.c_str(), static_cast<uint32_t>(path.size()));
			if (size > 0)
			{
				std::vector<char> buf(static_cast<size_t>(size) + 1);
				const int32_t got = ModFiles_Read(root.c_str(), path.c_str(), static_cast<uint32_t>(path.size()),
					buf.data(), static_cast<uint32_t>(buf.size()));
				if (got >= 0)
					out.assign(buf.data(), static_cast<size_t>(got));
			}
		}
	}
	return RetString(v, out);
}

static int64_t Native_FileWrite(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string path;
	std::string data;
	bool ok = false;
	if (ctx && ArgEnough(v, 3) && ArgMod(v, 1, mod) && ArgStr(v, 2, path, MODSCRIPT_FILE_PATH_MAX)
		&& ArgStr(v, 3, data, MODSCRIPT_FILE_MAX))
	{
		const std::wstring root = ModRoot(mod.nameSpace);
		if (root.size() < MAX_PATH)
		{
			ModFileQuota_t* const quota = s_hubs[ctx].FileQuota(mod.nameSpace, root.c_str());
			ok = ModFiles_Write(root.c_str(), quota, path.c_str(), static_cast<uint32_t>(path.size()),
				data.data(), static_cast<uint32_t>(data.size())) == CAFE_OK;
		}
	}
	return RetBool(v, ok);
}

static int64_t Native_FileDelete(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string path;
	bool ok = false;
	if (ctx && ArgEnough(v, 2) && ArgMod(v, 1, mod) && ArgStr(v, 2, path, MODSCRIPT_FILE_PATH_MAX))
	{
		const std::wstring root = ModRoot(mod.nameSpace);
		if (root.size() < MAX_PATH)
		{
			ModFileQuota_t* const quota = s_hubs[ctx].FileQuota(mod.nameSpace, root.c_str());
			ok = ModFiles_Delete(root.c_str(), quota, path.c_str(), static_cast<uint32_t>(path.size())) == CAFE_OK;
		}
	}
	return RetBool(v, ok);
}

static int64_t Native_FileExists(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string path;
	bool ok = false;
	if (ctx && ArgEnough(v, 2) && ArgMod(v, 1, mod) && ArgStr(v, 2, path, MODSCRIPT_FILE_PATH_MAX))
	{
		const std::wstring root = ModRoot(mod.nameSpace);
		if (root.size() < MAX_PATH)
			ok = ModFiles_Size(root.c_str(), path.c_str(), static_cast<uint32_t>(path.size())) >= 0;
	}
	return RetBool(v, ok);
}

static int64_t Native_FileList(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string dir;
	std::string names;
	if (ctx && ArgEnough(v, 2) && ArgMod(v, 1, mod) && ArgStr(v, 2, dir, MODSCRIPT_FILE_PATH_MAX))
	{
		const std::wstring root = ModRoot(mod.nameSpace);
		if (root.size() < MAX_PATH)
		{
			std::vector<char> buf(128 * 1024);
			const int32_t got = ModFiles_List(root.c_str(), dir.c_str(), static_cast<uint32_t>(dir.size()),
				buf.data(), static_cast<uint32_t>(buf.size()));
			if (got > 0)
				names.assign(buf.data(), static_cast<size_t>(got));
		}
	}
	std::vector<std::string> items;
	size_t pos = 0;
	while (pos < names.size())
	{
		const size_t n = strnlen(names.data() + pos, names.size() - pos);
		if (n == 0)
			break;
		items.emplace_back(names.data() + pos, n);
		pos += n + 1;
	}
	return S30Sq_ReturnStringArray(v, items);
}

//-----------------------------------------------------------------------------
// HTTP
//-----------------------------------------------------------------------------
static std::string HttpKey(int ctx, const ModScriptResolved_t& mod)
{
	return std::string(ctx == 2 ? "ui:" : "cl:") + mod.nameSpace;
}

static int64_t Native_HttpRequest(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string method;
	std::string url;
	std::string body;
	std::string headers;
	if (!ctx || !ArgEnough(v, 5) || !ArgMod(v, 1, mod) || !ArgStr(v, 2, method, 16)
		|| !ArgStr(v, 3, url, MODSCRIPT_HTTP_URL_MAX) || !ArgStr(v, 4, body, MODSCRIPT_HTTP_REQ_MAX)
		|| !ArgStr(v, 5, headers, MODSCRIPT_HTTP_HEADER_TEXT_MAX))
		return S30Sq_ReturnInt(v, 0);
	int methodId = -1;
	if (_stricmp(method.c_str(), "GET") == 0)
		methodId = 0;
	else if (_stricmp(method.c_str(), "POST") == 0)
		methodId = 1;
	if (methodId < 0 || mod.hosts.empty())
		return S30Sq_ReturnInt(v, 0);
	std::vector<const char*> hostPtrs;
	for (const std::string& h : mod.hosts)
		hostPtrs.push_back(h.c_str());
	const std::string key = HttpKey(ctx, mod);
	int32_t req = PluginHost_ModHttpRequest(key.c_str(), hostPtrs.data(), static_cast<int>(hostPtrs.size()), methodId,
		url.data(), static_cast<uint32_t>(url.size()), body.data(), static_cast<uint32_t>(body.size()),
		headers.data(), static_cast<uint32_t>(headers.size()));
	if (req <= 0)
		req = 0;
	return S30Sq_ReturnInt(v, req);
}

static int64_t Native_HttpStatus(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	if (!ctx || !ArgEnough(v, 2) || !ArgMod(v, 1, mod))
		return S30Sq_ReturnInt(v, 0);
	return S30Sq_ReturnInt(v, PluginHost_ModHttpStatus(HttpKey(ctx, mod).c_str(), S30Sq_GetInt(v, 2)));
}

static int64_t Native_HttpBody(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string out;
	if (ctx && ArgEnough(v, 2) && ArgMod(v, 1, mod))
	{
		uint32_t len = 0;
		const uint8_t* const body = PluginHost_ModHttpBody(HttpKey(ctx, mod).c_str(), S30Sq_GetInt(v, 2), &len);
		if (body && len)
			out.assign(reinterpret_cast<const char*>(body), len);
	}
	return RetString(v, out);
}

static int64_t Native_HttpFree(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	if (ctx && ArgEnough(v, 2) && ArgMod(v, 1, mod))
		PluginHost_ModHttpFree(HttpKey(ctx, mod).c_str(), S30Sq_GetInt(v, 2));
	return S30Sq_ReturnVoid(v);
}

//-----------------------------------------------------------------------------
// Flowstate API
//-----------------------------------------------------------------------------
static int64_t Native_JsonTokenOpen(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	std::string text;
	int handle = 0;
	if (ctx && ArgEnough(v, 1) && ArgStr(v, 1, text, MODSCRIPT_JSON_TEXT_MAX))
		handle = s_hubs[ctx].JsonTokenOpen(text.data(), text.size());
	return S30Sq_ReturnInt(v, handle);
}

static int64_t Native_JsonTokenNext(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	std::vector<std::string> tokens;
	if (ctx && ArgEnough(v, 1))
		s_hubs[ctx].JsonTokenNext(S30Sq_GetInt(v, 1), tokens);
	return S30Sq_ReturnStringArray(v, tokens);
}

static int64_t Native_JsonTokenClose(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	if (ctx && ArgEnough(v, 1))
		s_hubs[ctx].JsonTokenClose(S30Sq_GetInt(v, 1));
	return S30Sq_ReturnVoid(v);
}

static int64_t Native_JsonQuote(HSQUIRRELVM_S30 v)
{
	std::string text;
	std::string out;
	if (ArgEnough(v, 1) && ArgStr(v, 1, text, MODSCRIPT_JSON_TEXT_MAX))
		out = ModScript_JsonQuote(text.data(), text.size());
	return RetString(v, out);
}

static int64_t Native_FileSize(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string path;
	int32_t size = -1;
	if (ctx && ArgEnough(v, 2) && ArgMod(v, 1, mod) && ArgStr(v, 2, path, MODSCRIPT_FILE_PATH_MAX))
	{
		const std::wstring root = ModRoot(mod.nameSpace);
		if (root.size() < MAX_PATH)
		{
			const int32_t got = ModFiles_Size(root.c_str(), path.c_str(), static_cast<uint32_t>(path.size()));
			if (got >= 0)
				size = got;
		}
	}
	return S30Sq_ReturnInt(v, size);
}

static int64_t Native_FileIsFolder(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	std::string path;
	bool ok = false;
	if (ctx && ArgEnough(v, 2) && ArgMod(v, 1, mod) && ArgStr(v, 2, path, MODSCRIPT_FILE_PATH_MAX))
	{
		const std::wstring root = ModRoot(mod.nameSpace);
		if (root.size() < MAX_PATH)
			ok = ModFiles_IsFolder(root.c_str(), path.c_str(), static_cast<uint32_t>(path.size()));
	}
	return RetBool(v, ok);
}

static int64_t Native_FileSpaceRemaining(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	ModScriptResolved_t mod;
	int32_t left = -1;
	if (ctx && ArgEnough(v, 1) && ArgMod(v, 1, mod))
	{
		const std::wstring root = ModRoot(mod.nameSpace);
		if (root.size() < MAX_PATH)
			left = ModFiles_SpaceRemaining(s_hubs[ctx].FileQuota(mod.nameSpace, root.c_str()));
	}
	return S30Sq_ReturnInt(v, left);
}

static int64_t Native_ModsEpoch(HSQUIRRELVM_S30 v)
{
	return S30Sq_ReturnInt(v, static_cast<int>(S30Mods_SessionEpoch()));
}

static int64_t Native_Log(HSQUIRRELVM_S30 v)
{
	std::string text;
	if (ArgEnough(v, 1) && ArgStr(v, 1, text, 1024))
		S30Log("[FLOWSTATE] %s\n", text.c_str());
	return S30Sq_ReturnVoid(v);
}

static int64_t Native_GetModSettings(HSQUIRRELVM_S30 v)
{
	if (VmCtx(v) != 2)
		return S30Sq_ReturnStringArray(v, {});
	std::vector<std::string> records;
	S30Mods_SettingsRecords(records);
	return S30Sq_ReturnStringArray(v, records);
}

static int64_t Native_ModSettingsOwnedBy(HSQUIRRELVM_S30 v)
{
	std::string conVar;
	if (ArgEnough(v, 1) && ArgStr(v, 1, conVar, 64))
		return RetString(v, S30Mods_ConVarOwner(conVar.c_str()));
	return RetString(v, "");
}

static void ModConDispatch(int nArgs, const char* const* ppszArgs)
{
	if (nArgs < 1 || !ppszArgs || !ppszArgs[0])
		return;
	const std::string name(ppszArgs[0]);
	if (!ModScript_ConNameOk(name.c_str(), name.size()))
		return;
	const int nArgs2 = nArgs - 1;
	if (nArgs2 > MODSCRIPT_CON_MAX_ARGS)
	{
		S30Log("[FLOWSTATE] concommand %s dropped: more than %d args\n", name.c_str(), MODSCRIPT_CON_MAX_ARGS);
		return;
	}
	std::vector<std::string> args;
	args.reserve(static_cast<size_t>(nArgs2));
	size_t nBytes = name.size();
	for (int i = 1; i < nArgs; ++i)
	{
		const char* const psz = ppszArgs[i] ? ppszArgs[i] : "";
		nBytes += 1 + strlen(psz);
		if (nBytes > MODSCRIPT_CON_MAX_LINE)
		{
			S30Log("[FLOWSTATE] concommand %s dropped: line over %d bytes\n", name.c_str(), MODSCRIPT_CON_MAX_LINE);
			return;
		}
		args.emplace_back(psz);
	}
	if (!s_conHub.Queue(name, args))
		S30Log("[FLOWSTATE] concommand %s dropped: queue full\n", name.c_str());
}

static int64_t Native_ConCommandRegister(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	std::string name;
	std::string help;
	bool ok = false;
	if (ctx && ArgEnough(v, 2) && ArgStr(v, 1, name, MODSCRIPT_CON_KEY_MAX) && ArgStr(v, 2, help, MODSCRIPT_CON_HELP_MAX))
	{
		const char* pszWhy = nullptr;
		if (!ModScript_ConNameOk(name.c_str(), name.size()))
			pszWhy = "name must be [a-z][a-z0-9_]{2,63}";
		else if (!S30ConVarPolicy_MayDefine(name.c_str()))
			pszWhy = "protected name";
		else if (!s_conHub.IsOwned(name) && (S30ConCommand_FindCommandBase(name.c_str()) != nullptr
			|| S30Commands_Exists(name.c_str()) || PluginHost_OwnsCommandName(name.c_str())))
			pszWhy = "name already taken by an engine, SDK or plugin command or convar";
		if (pszWhy)
		{
			S30Log("[FLOWSTATE] concommand %s refused: %s\n", name.c_str(), pszWhy);
		}
		else
		{
			const int nReg = s_conHub.Register(ctx, name);
			if (!nReg)
			{
				S30Log("[FLOWSTATE] concommand %s refused: already registered in this VM or more than %d names\n",
					name.c_str(), MODSCRIPT_CON_MAX_NAMES);
			}
			else if (nReg == 1)
			{
				ok = true;
			}
			else
			{
				ok = S30Commands_RegisterMod(name.c_str(), help.c_str(), ModConDispatch);
				if (!ok)
				{
					s_conHub.Forget(ctx, name);
					S30Log("[FLOWSTATE] concommand %s refused: command table full\n", name.c_str());
				}
			}
		}
	}
	return RetBool(v, ok);
}

static int64_t Native_ConCommandArgs(HSQUIRRELVM_S30 v)
{
	const int ctx = VmCtx(v);
	if (!ctx)
		return S30Sq_ReturnStringArray(v, {});
	return S30Sq_ReturnStringArray(v, s_conHub.Staged(ctx));
}

static int64_t Native_ChatClientSetHook(HSQUIRRELVM_S30 v)
{
	if (VmCtx(v) == 1 && ArgEnough(v, 1))
		S30Chat_SetHook(S30Sq_GetBool(v, 1));
	return S30Sq_ReturnVoid(v);
}

static int64_t Native_ChatClientSetResult(HSQUIRRELVM_S30 v)
{
	std::string text;
	if (VmCtx(v) == 1 && ArgEnough(v, 2) && ArgStr(v, 2, text, 16384))
		S30Chat_SetClientResult(S30Sq_GetBool(v, 1), text.data(), text.size());
	return S30Sq_ReturnVoid(v);
}

static int64_t Native_ChatWrite(HSQUIRRELVM_S30 v)
{
	std::string text;
	if (VmCtx(v) == 1 && ArgEnough(v, 4) && ArgStr(v, 1, text, 1024))
		S30Chat_ChatWrite(text.c_str(), static_cast<uint8_t>(S30Sq_GetInt(v, 2)), static_cast<uint8_t>(S30Sq_GetInt(v, 3)),
			static_cast<uint8_t>(S30Sq_GetInt(v, 4)));
	return S30Sq_ReturnVoid(v);
}

void ModScriptNatives_FrameTick(void)
{
	if (S30Commands_IsModDirty() && S30ConCommand_IsReady())
	{
		S30Commands_TakeModDirty();
		S30ConCommand_RegisterSdkCommands();
	}
	ModScriptConLine_t line;
	// A command may queue itself again; that one runs next frame.
	for (size_t nLeft = s_conHub.QueuedCount(); nLeft && s_conHub.Pop(line); --nLeft)
	{
		bool bAny = false;
		for (int ctx = 1; ctx <= 2; ++ctx)
		{
			if (!s_conHub.VmHas(ctx, line.name))
				continue;
			void* const pVM = ctx == 1 ? S30ScriptRemote_ClientVM() : S30ScriptRemote_UIVM();
			if (!pVM)
				continue;
			s_conHub.SetStaged(ctx, line.args);
			S30ScriptArg_t arg = {};
			arg.eType = S30ScriptArg_t::STRING;
			arg.pszString = line.name.c_str();
			const int nResult = S30ScriptRemote_Call(pVM, "CodeCallback_Flowstate_ConCommand", &arg, 1);
			s_conHub.ClearStaged(ctx);
			if (nResult != -10 && nResult != -12)
				bAny = true;
		}
		if (!bAny)
			S30Log("%s is not available right now\n", line.name.c_str());
	}
	S30Chat_FrameTick();
}

//-----------------------------------------------------------------------------
// Registration
//-----------------------------------------------------------------------------
struct ModScriptNative_t
{
	const char* name;
	const char* returnType;
	const char* params;
	S30NativeFn_t fn;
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
};

void ModScriptNatives_Register(void)
{
	for (const ModScriptNative_t& n : s_natives)
		S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, n.name, n.returnType, n.params, n.fn);
	S30Natives_Add(S30_VM_UI, "_Flowstate_GetModSettings", "array< string >", "", Native_GetModSettings);
	S30Natives_Add(S30_VM_CLIENT | S30_VM_UI, "_Flowstate_ModSettings_OwnedBy", "string", "string conVar", Native_ModSettingsOwnedBy);
	S30Natives_Add(S30_VM_CLIENT, "_Flowstate_ChatClientSetHook", "void", "bool enabled", Native_ChatClientSetHook);
	S30Natives_Add(S30_VM_CLIENT, "_Flowstate_ChatClientSetResult", "void", "bool blocked, string text", Native_ChatClientSetResult);
	S30Natives_Add(S30_VM_CLIENT, "_Flowstate_ChatWrite", "void", "string text, int r, int g, int b", Native_ChatWrite);
}

void ModScriptNatives_OnVmStart(int nCtx)
{
	if (nCtx < 1 || nCtx > 2)
		return;
	EngineMods_OnEvent(FLOWSTATE_ENGINE_EV_BEFORE_VM_CREATE, reinterpret_cast<void*>(static_cast<intptr_t>(nCtx)), nullptr);
	S30ScriptsDisk_DevReload();
	s_hubs[nCtx].Reset();
	s_conHub.ResetVm(nCtx);
	PluginHost_ModHttpResetPrefix(nCtx == 2 ? "ui:" : "cl:");
	if (nCtx == 1)
		S30Chat_OnVmStart();
	EngineMods_OnEvent(FLOWSTATE_ENGINE_EV_AFTER_VM_CREATE, reinterpret_cast<void*>(static_cast<intptr_t>(nCtx)), nullptr);
}
