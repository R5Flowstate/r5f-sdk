#include "core/stdafx.h"
#include "pluginhost.h"
#include "plugin_verify.h"
#include <psapi.h>

static void SetErr(char* err, uint32_t cap, const char* msg)
{
	if (err && cap)
		strncpy_s(err, cap, msg ? msg : "", _TRUNCATE);
}

static bool Range(size_t size, size_t off, size_t n)
{
	if (n > size)
		return false;
	return off <= size - n;
}

static bool RvaToOff(const IMAGE_SECTION_HEADER* sec, int nsec, uint32_t rva, uint32_t need, size_t limit, bool mapped, uint32_t* off)
{
	if (!sec || !off || need == 0 || rva == 0)
		return false;
	if ((uint64_t)rva + need < rva)
		return false;
	if (mapped)
	{
		if ((uint64_t)rva + need > limit)
			return false;
		for (int i = 0; i < nsec; ++i)
		{
			uint32_t va = sec[i].VirtualAddress;
			uint32_t span = sec[i].Misc.VirtualSize;
			if (span < sec[i].SizeOfRawData)
				span = sec[i].SizeOfRawData;
			if ((uint64_t)va + span < va)
				continue;
			if (rva >= va && (uint64_t)rva + need <= (uint64_t)va + span)
			{
				*off = rva;
				return true;
			}
		}
		return false;
	}
	for (int i = 0; i < nsec; ++i)
	{
		uint32_t va = sec[i].VirtualAddress;
		uint32_t raw = sec[i].PointerToRawData;
		uint32_t rawSize = sec[i].SizeOfRawData;
		if (rva < va)
			continue;
		uint32_t delta = rva - va;
		if ((uint64_t)delta + need > rawSize)
			continue;
		if ((uint64_t)raw + delta + need > limit)
			return false;
		*off = raw + delta;
		return true;
	}
	return false;
}

static bool PeOk(const uint8_t* b, size_t size, bool mapped)
{
	if (!b || size < sizeof(IMAGE_DOS_HEADER))
		return false;
	const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)b;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE)
		return false;
	if (dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER))
		return false;
	size_t ntOff = (size_t)dos->e_lfanew;
	if (!Range(size, ntOff, sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER)))
		return false;
	if (*(const DWORD*)(b + ntOff) != IMAGE_NT_SIGNATURE)
		return false;
	const IMAGE_FILE_HEADER* fh = (const IMAGE_FILE_HEADER*)(b + ntOff + sizeof(DWORD));
	if (fh->Machine != IMAGE_FILE_MACHINE_AMD64)
		return false;
	if ((fh->Characteristics & IMAGE_FILE_DLL) == 0)
		return false;
	if (fh->NumberOfSections == 0 || fh->NumberOfSections > 96)
		return false;
	size_t optOff = ntOff + sizeof(DWORD) + sizeof(IMAGE_FILE_HEADER);
	const DWORD kDirNeed = (DWORD)(offsetof(IMAGE_OPTIONAL_HEADER64, DataDirectory) + (IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT + 1) * sizeof(IMAGE_DATA_DIRECTORY));
	if (fh->SizeOfOptionalHeader < kDirNeed)
		return false;
	if (!Range(size, optOff, fh->SizeOfOptionalHeader))
		return false;
	const IMAGE_OPTIONAL_HEADER64* opt = (const IMAGE_OPTIONAL_HEADER64*)(b + optOff);
	if (opt->Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
		return false;
	if (opt->AddressOfEntryPoint != 0)
		return false;
	if (opt->NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT)
		return false;
	size_t secOff = optOff + fh->SizeOfOptionalHeader;
	if (!Range(size, secOff, (size_t)fh->NumberOfSections * sizeof(IMAGE_SECTION_HEADER)))
		return false;
	const IMAGE_SECTION_HEADER* sec = (const IMAGE_SECTION_HEADER*)(b + secOff);
	for (WORD i = 0; i < fh->NumberOfSections; ++i)
	{
		DWORD ch = sec[i].Characteristics;
		if ((ch & IMAGE_SCN_MEM_WRITE) && (ch & IMAGE_SCN_MEM_EXECUTE))
			return false;
	}
	const IMAGE_DATA_DIRECTORY* dir = opt->DataDirectory;
	if (dir[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress != 0 || dir[IMAGE_DIRECTORY_ENTRY_IMPORT].Size != 0)
		return false;
	if (dir[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress != 0 || dir[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].Size != 0)
		return false;
	if (dir[IMAGE_DIRECTORY_ENTRY_TLS].VirtualAddress != 0 || dir[IMAGE_DIRECTORY_ENTRY_TLS].Size != 0)
		return false;
	if (dir[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress == 0 || dir[IMAGE_DIRECTORY_ENTRY_EXPORT].Size < sizeof(IMAGE_EXPORT_DIRECTORY))
		return false;
	uint32_t expOff = 0;
	if (!RvaToOff(sec, fh->NumberOfSections, dir[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress, (uint32_t)sizeof(IMAGE_EXPORT_DIRECTORY), size, mapped, &expOff))
		return false;
	const IMAGE_EXPORT_DIRECTORY* exp = (const IMAGE_EXPORT_DIRECTORY*)(b + expOff);
	if (exp->NumberOfNames != 1 || exp->NumberOfFunctions < 1)
		return false;
	uint32_t namesOff = 0;
	if (!RvaToOff(sec, fh->NumberOfSections, exp->AddressOfNames, sizeof(DWORD), size, mapped, &namesOff))
		return false;
	uint32_t nameRva = *(const uint32_t*)(b + namesOff);
	uint32_t nameOff = 0;
	if (!RvaToOff(sec, fh->NumberOfSections, nameRva, 16, size, mapped, &nameOff))
		return false;
	if (memcmp(b + nameOff, "CafePlugin_Init", 16) != 0)
		return false;
	uint32_t ordsOff = 0;
	if (!RvaToOff(sec, fh->NumberOfSections, exp->AddressOfNameOrdinals, sizeof(WORD), size, mapped, &ordsOff))
		return false;
	uint16_t ord = *(const uint16_t*)(b + ordsOff);
	if ((uint32_t)ord >= exp->NumberOfFunctions)
		return false;
	uint32_t funcsOff = 0;
	if (!RvaToOff(sec, fh->NumberOfSections, exp->AddressOfFunctions, ((uint32_t)ord + 1) * sizeof(DWORD), size, mapped, &funcsOff))
		return false;
	uint32_t funcRva = ((const uint32_t*)(b + funcsOff))[ord];
	if (funcRva == 0)
		return false;
	uint32_t expRva = dir[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
	uint32_t expSize = dir[IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
	if (funcRva >= expRva && funcRva < expRva + expSize)
		return false;
	return true;
}

static bool SameId(const FILE_ID_INFO* a, const FILE_ID_INFO* b)
{
	if (!a || !b)
		return false;
	if (a->VolumeSerialNumber != b->VolumeSerialNumber)
		return false;
	return memcmp(&a->FileId, &b->FileId, sizeof(a->FileId)) == 0;
}

static bool ShaEq(const uint8_t* a, const uint8_t* b)
{
	uint8_t d = 0;
	for (int i = 0; i < 32; ++i)
		d = (uint8_t)(d | (a[i] ^ b[i]));
	return d == 0;
}

void PluginNative_Unload(CafePluginRec* p)
{
	if (!p)
		return;
	if (p->nativeMod)
	{
		PluginHost_CrashUnwatch(p->nativeMod);
		FreeLibrary((HMODULE)p->nativeMod);
		p->nativeMod = NULL;
	}
	memset(&p->native, 0, sizeof(p->native));
}

int32_t PluginNative_Call(CafePluginRec* p, int cb, int32_t a, int32_t b, int32_t c, bool* invoked)
{
	if (invoked)
		*invoked = false;
	if (!p)
		return CAFE_ERR;
	int32_t rc = CAFE_OK;
	bool ran = false;
	switch (cb)
	{
	case CAFE_CB_INIT:
		if (p->native.plugin_init)
		{
			rc = p->native.plugin_init();
			ran = true;
		}
		else
			rc = CAFE_ERR;
		break;
	case CAFE_CB_SHUTDOWN:
		if (p->native.plugin_shutdown)
		{
			rc = p->native.plugin_shutdown();
			ran = true;
		}
		break;
	case CAFE_CB_LEVEL_INIT:
		if (p->native.on_level_init)
		{
			rc = p->native.on_level_init();
			ran = true;
		}
		break;
	case CAFE_CB_LEVEL_SHUTDOWN:
		if (p->native.on_level_shutdown)
		{
			rc = p->native.on_level_shutdown();
			ran = true;
		}
		break;
	case CAFE_CB_FRAME:
		if (p->native.on_frame)
		{
			rc = p->native.on_frame();
			ran = true;
		}
		break;
	case CAFE_CB_CONNECT:
		if (p->native.on_client_connect)
		{
			rc = p->native.on_client_connect(a);
			ran = true;
		}
		break;
	case CAFE_CB_DISCONNECT:
		if (p->native.on_client_disconnect)
		{
			rc = p->native.on_client_disconnect(a);
			ran = true;
		}
		break;
	case CAFE_CB_CHAT:
		if (p->native.on_chat)
		{
			rc = p->native.on_chat(a, b);
			ran = true;
		}
		break;
	case CAFE_CB_USERCMD:
		if (p->native.on_usercmd)
		{
			rc = p->native.on_usercmd(a);
			ran = true;
		}
		break;
	case CAFE_CB_NET:
		if (p->native.on_net)
		{
			rc = p->native.on_net(a);
			ran = true;
		}
		break;
	case CAFE_CB_NATIVE:
		if (p->native.on_native)
		{
			rc = p->native.on_native(a, b);
			ran = true;
		}
		break;
	case CAFE_CB_COMMAND:
		if (p->native.on_command)
		{
			rc = p->native.on_command(a);
			ran = true;
		}
		break;
	case CAFE_CB_TIMER:
		if (p->native.on_timer)
		{
			rc = p->native.on_timer(a);
			ran = true;
		}
		break;
	case CAFE_CB_HTTP:
		if (p->native.on_http)
		{
			rc = p->native.on_http(a, b, c);
			ran = true;
		}
		break;
	case CAFE_CB_PLAYER_SPAWNED:
		if (p->native.on_player_spawned)
		{
			rc = p->native.on_player_spawned(a);
			ran = true;
		}
		break;
	case CAFE_CB_PLAYER_KILLED:
		if (p->native.on_player_killed)
		{
			rc = p->native.on_player_killed(a, b);
			ran = true;
		}
		break;
	case CAFE_CB_DAMAGE:
		if (p->native.on_damage)
		{
			rc = p->native.on_damage(static_cast<uint32_t>(a), static_cast<uint32_t>(b), c);
			ran = true;
		}
		break;
	case CAFE_CB_PLUGIN_MSG:
		if (p->native.on_plugin_message)
		{
			rc = p->native.on_plugin_message(a, b);
			ran = true;
		}
		break;
	default:
		rc = CAFE_ERR;
		break;
	}
	if (invoked)
		*invoked = ran;
	return rc;
}

bool PluginNative_Load(CafePluginRec* p, const wchar_t* path, const uint8_t* expectSha, uint32_t expectSize, char* err, uint32_t errCap)
{
	SetErr(err, errCap, "");
	if (!p || !path || !path[0])
	{
		SetErr(err, errCap, "other");
		return false;
	}
	HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
	{
		SetErr(err, errCap, "other");
		return false;
	}
	LARGE_INTEGER sz;
	if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 1 || sz.QuadPart > 16 * 1024 * 1024)
	{
		CloseHandle(h);
		SetErr(err, errCap, "hash");
		return false;
	}
	if (expectSize && (uint32_t)sz.QuadPart != expectSize)
	{
		CloseHandle(h);
		SetErr(err, errCap, "hash");
		return false;
	}
	uint32_t n = (uint32_t)sz.QuadPart;
	uint8_t* bytes = (uint8_t*)malloc(n);
	if (!bytes)
	{
		CloseHandle(h);
		SetErr(err, errCap, "other");
		return false;
	}
	uint32_t gotTotal = 0;
	BOOL readOk = TRUE;
	while (gotTotal < n && readOk)
	{
		DWORD chunk = n - gotTotal;
		if (chunk > 65536)
			chunk = 65536;
		DWORD got = 0;
		readOk = ReadFile(h, bytes + gotTotal, chunk, &got, NULL);
		if (!readOk || got == 0)
			break;
		gotTotal += got;
	}
	if (!readOk || gotTotal != n)
	{
		free(bytes);
		CloseHandle(h);
		SetErr(err, errCap, "other");
		return false;
	}
	uint8_t sha[32];
	if (!PluginVerify_Sha256(bytes, n, sha))
	{
		free(bytes);
		CloseHandle(h);
		SetErr(err, errCap, "hash");
		return false;
	}
	if (expectSha && !ShaEq(sha, expectSha))
	{
		free(bytes);
		CloseHandle(h);
		SetErr(err, errCap, "hash");
		return false;
	}
	memcpy(p->sha, sha, 32);
	PluginVerify_Hex(p->sha, p->shaHex);
	memcpy(p->sha8, p->shaHex, 8);
	p->sha8[8] = 0;
	p->artifactSize = n;
	if (PluginHost_Quarantined(p->id, p->sha8))
	{
		free(bytes);
		CloseHandle(h);
		SetErr(err, errCap, "quarantine");
		return false;
	}
	if (!PeOk(bytes, n, false))
	{
		free(bytes);
		CloseHandle(h);
		SetErr(err, errCap, "other");
		return false;
	}
	free(bytes);
	FILE_ID_INFO idInfo;
	memset(&idInfo, 0, sizeof(idInfo));
	if (!GetFileInformationByHandleEx(h, FileIdInfo, &idInfo, sizeof(idInfo)))
	{
		CloseHandle(h);
		SetErr(err, errCap, "other");
		return false;
	}
	HMODULE mod = LoadLibraryExW(path, NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
	if (!mod)
	{
		CloseHandle(h);
		SetErr(err, errCap, "other");
		return false;
	}
	wchar_t mapped[1024];
	DWORD mn = GetMappedFileNameW(GetCurrentProcess(), mod, mapped, 1024);
	if (mn == 0 || mn >= 1000)
	{
		CloseHandle(h);
		FreeLibrary(mod);
		SetErr(err, errCap, "other");
		return false;
	}
	mapped[mn] = 0;
	wchar_t globalPath[1100];
	if (_snwprintf_s(globalPath, 1100, _TRUNCATE, L"\\\\?\\GLOBALROOT%s", mapped) < 0)
	{
		CloseHandle(h);
		FreeLibrary(mod);
		SetErr(err, errCap, "other");
		return false;
	}
	HANDLE hMap = CreateFileW(globalPath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (hMap == INVALID_HANDLE_VALUE)
	{
		CloseHandle(h);
		FreeLibrary(mod);
		SetErr(err, errCap, "other");
		return false;
	}
	FILE_ID_INFO mapInfo;
	memset(&mapInfo, 0, sizeof(mapInfo));
	bool same = GetFileInformationByHandleEx(hMap, FileIdInfo, &mapInfo, sizeof(mapInfo)) && SameId(&idInfo, &mapInfo);
	CloseHandle(hMap);
	CloseHandle(h);
	if (!same)
	{
		FreeLibrary(mod);
		SetErr(err, errCap, "other");
		return false;
	}
	const uint8_t* base = (const uint8_t*)mod;
	const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER))
	{
		FreeLibrary(mod);
		SetErr(err, errCap, "other");
		return false;
	}
	const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
	uint32_t image = nt->OptionalHeader.SizeOfImage;
	if (image < sizeof(IMAGE_DOS_HEADER) || image > 32 * 1024 * 1024)
	{
		FreeLibrary(mod);
		SetErr(err, errCap, "other");
		return false;
	}
	if (!PeOk(base, image, true))
	{
		FreeLibrary(mod);
		SetErr(err, errCap, "other");
		return false;
	}
	CafePluginInitFn fn = (CafePluginInitFn)GetProcAddress(mod, "CafePlugin_Init");
	if (!fn)
	{
		FreeLibrary(mod);
		SetErr(err, errCap, "other");
		return false;
	}
	p->nativeMod = mod;
	sprintf_s(p->crashLine, sizeof(p->crashLine), "%s@%s\r\n", p->id, p->sha8);
	p->crashLineLen = (uint32_t)strlen(p->crashLine);
	PluginHost_CrashWatch(mod, p->crashLine, p->crashLineLen);
	memset(&p->native, 0, sizeof(p->native));
	p->native.cbSize = (uint32_t)sizeof(p->native);
	p->native.apiVersion = CAFE_PLUGIN_API_VERSION;
	const CafeHost* host = PluginHost_Table();
	CafePluginRec* prev = PluginHost_Current();
	int prevCtx = PluginHost_Context();
	PluginHost_Bind(p);
	int32_t rc = fn(host, &p->native);
	PluginHost_Unbind(prev, prevCtx);
	// v1 artifacts declare the smaller struct that ends at on_command; the
	// v2 callbacks live past it and stay NULL from the memset above.
	const uint32_t minPluginSize = (uint32_t)offsetof(CafePlugin, on_timer);
	if (rc != CAFE_OK || p->native.cbSize < minPluginSize)
	{
		PluginHost_CrashUnwatch(mod);
		SetErr(err, errCap, "other");
		return false;
	}
	return true;
}
