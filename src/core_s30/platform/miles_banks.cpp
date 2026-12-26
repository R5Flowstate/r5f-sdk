//=============================================================================//
//
// Purpose: load the Flowstate Miles banks next to the stock one on the S30 client.
//
// CSOM init opens the project first and reads banks.rson after, so the bank set
// is resolved once, at the project open, and both hooks serve that one result.
//
// A bank file set is <bank>.mbnk, <bank>_stream.mstr and one 32-byte
// <bank>_<language>.mstr per project language: the engine fails hard on any audio
// file it cannot open, so a bank missing one of them is never appended.
//
//=============================================================================//
#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <string>
#include <vector>
#include "thirdparty/detours/include/detours.h"
#include "miles_banks.h"
#include "mods.h"
#include "s30_log.h"
#include "s30_pattern.h"

// Bank-list loader: fills 16 x 64-byte names, count at +1024, from banks.rson.
static const char* const s_pszPatternBankList =
	"48 8B C4 48 81 EC 88 00 00 00 48 89 58 08 48 8D 15 ?? ?? ?? ?? 4C 89 68 E8";
// CSOM init: mov rcx, driver / lea r9, "audio" / mov r8, rdi / lea rdx, project path / call ProjectLoad.
static const char* const s_pszPatternProjectLoadCall =
	"48 8B 0D ?? ?? ?? ?? 4C 8D 0D ?? ?? ?? ?? 4C 8B C7 48 8D 15 ?? ?? ?? ?? E8 ?? ?? ?? ?? 85 C0 75";
static constexpr size_t PROJECT_CALL_LEA_RDX = 17;
static constexpr size_t PROJECT_CALL_E8 = 24;
// Builds the event name table from every open bank: the array at +56, the count at +16
// of the sound state that the lea at +0x74 names.
static const char* const s_pszPatternEventTable =
	"48 8B C4 41 54 41 56 41 57 48 83 EC 70 48 89 58 18 48 8B 1D ?? ?? ?? ?? 48 89 68 E0 48 89 78 D0 4C 89 68 C8 48 85 DB 74 30";
static constexpr size_t EVENT_TABLE_LEA_STATE = 0x74;
static constexpr size_t SOUND_STATE_BANK_COUNT = 16;
static constexpr size_t SOUND_STATE_BANKS = 56;
static constexpr size_t BANK_HANDLE_IMAGE = 16;

static const char kStockProjectPath[] = "audio\\ship\\audio.mprj";
static const char kSidecarRel[] = "audio\\ship\\audio.mprj.flowstate";
static const char kShipRel[] = "audio\\ship\\";
static const char kCustomBank[] = "custom";

static constexpr int BANK_NAME_STRIDE = 64;
static constexpr int BANK_COUNT_OFF = 1024;
static constexpr unsigned int BANK_LIST_CAP = 16;
static constexpr unsigned int CUSTOM_BANK_INDEX = 1;
static constexpr unsigned int MAX_BANK_INDEX = 15;
// The engine's audio file cache keys on the first 63 path chars; the longest file
// of a set is "audio\ship\<bank>_japanese.mstr".
static constexpr size_t MAX_BANK_NAME = 38;
static constexpr unsigned long long MAX_BANK_FILE = 64ull * 1024 * 1024;
static constexpr unsigned long long MAX_PROJECT_FILE = 64ull * 1024 * 1024;

// KNBC v49 header.
static constexpr unsigned int MBNK_HEADER = 0xA0;
static constexpr unsigned int MBNK_VERSION = 49;
static constexpr unsigned int MBNK_OFF_FILESIZE = 0x08;
static constexpr unsigned int MBNK_OFF_ID = 0x0C;       // an event id is {this, event index}
static constexpr unsigned int MBNK_OFF_BUILDTAG = 0x10;
static constexpr unsigned int MBNK_OFF_DIGEST = 0x14;
static constexpr unsigned int MBNK_OFF_INDEX = 0x18;     // u8
static constexpr unsigned int MBNK_OFF_PATCHES = 0x1A;   // u8, stream sets
static constexpr unsigned int MBNK_OFF_LANGS = 0x1B;     // u8
static constexpr unsigned int MBNK_OFF_LOCSOUNDS = 0x3C;
static constexpr unsigned int MBNK_OFF_EVENTS = 0x68;    // u64, {u32 name, u32 action offset}
static constexpr unsigned int MBNK_OFF_NAME = 0x48;      // u64 file offset
static constexpr unsigned int MBNK_OFF_STATEBYTES = 0x28;
static constexpr unsigned int MBNK_OFF_RESIDENT = 0x2C;
static constexpr unsigned int MBNK_OFF_SOUNDS = 0x34;
static constexpr unsigned int MBNK_OFF_SOUNDCOUNT = 0x38;
static constexpr unsigned int MBNK_SOUND_SIZE = 80;
static constexpr unsigned int MBNK_SOUND_OWNER = 0x17;   // u8, the bank's own index

// The bank tool ends the resident part with {u32 table offset, u32 count, u32 first
// state number, "FSRL"}; the table holds the file offset of every state number. With it
// the loader can give the bank any free index, so two mods never fight over one.
static constexpr unsigned int RELOC_FOOTER = 16;
// Live voices are matched by state number across banks: each index owns one window.
static constexpr unsigned int STATE_WINDOW = 0x10000;

// JRPC v46 project.
static constexpr unsigned int MPRJ_VERSION = 46;
static constexpr unsigned int MPRJ_OFF_FILESIZE = 0x08;
static constexpr unsigned int MPRJ_OFF_DIGEST = 0x0C;
static constexpr unsigned int MPRJ_OFF_STRINGS = 0x18;   // u64
static constexpr unsigned int MPRJ_OFF_BANKS = 0x68;     // u64, {u32 name, u32 digest}
static constexpr unsigned int MPRJ_OFF_LANGNAMES = 0x98; // u64, u32 string offsets
static constexpr unsigned int MPRJ_OFF_LANGCOUNT = 0xE8;
static constexpr unsigned int MPRJ_OFF_BANKCOUNT = 0x102; // u8
static constexpr unsigned int MPRJ_OFF_BUILDTAG = 0x118;
static constexpr unsigned int MPRJ_MIN_SIZE = 0x120;
static constexpr unsigned int MPRJ_MAX_LANGS = 32;

static constexpr unsigned int RTSC_SIZE = 32;

typedef __int64(__fastcall* LoadBankList_t)(char* pBankList, __int64 a2, __int64 a3, __int64 a4);
static LoadBankList_t v_LoadBankList = nullptr;
typedef __int64(__fastcall* ProjectLoad_t)(__int64 hDriver, const char* pszPath, const char* pszLanguage, const char* pszRoot);
static ProjectLoad_t v_ProjectLoad = nullptr;
typedef void(__fastcall* BuildEventTable_t)(void);
static BuildEventTable_t v_BuildEventTable = nullptr;
static const char* s_pSoundState = nullptr;
static const char* s_pszEngineProjectPath = nullptr;

struct MilesBank_t
{
	std::string name;
	unsigned int index = 0;
	unsigned int digest = 0;
	bool relocatable = false;
	std::string origin;
};

static std::mutex s_mtx;
static bool s_bResolved = false;
static bool s_bSidecarReady = false;
static std::vector<MilesBank_t> s_banks;

//-----------------------------------------------------------------------------
static unsigned int Banks_U32(const unsigned char* p, size_t off)
{
	unsigned int v = 0;
	memcpy(&v, p + off, sizeof(v));
	return v;
}

static unsigned long long Banks_U64(const unsigned char* p, size_t off)
{
	unsigned long long v = 0;
	memcpy(&v, p + off, sizeof(v));
	return v;
}

static std::string Banks_Abs(const std::string& rel)
{
	return S30Mods_InstallRoot() + rel;
}

static bool Banks_FileSize(const std::string& abs, unsigned long long* pSize, FILETIME* pWrite = nullptr)
{
	WIN32_FILE_ATTRIBUTE_DATA fad = {};
	if (!GetFileAttributesExA(abs.c_str(), GetFileExInfoStandard, &fad) || (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
		return false;
	*pSize = (static_cast<unsigned long long>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
	if (pWrite)
		*pWrite = fad.ftLastWriteTime;
	return true;
}

static bool Banks_Read(const std::string& abs, unsigned long long nOffset, void* pOut, DWORD nSize)
{
	const HANDLE h = CreateFileA(abs.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	LARGE_INTEGER li = {};
	li.QuadPart = static_cast<LONGLONG>(nOffset);
	DWORD nRead = 0;
	const bool bOk = SetFilePointerEx(h, li, NULL, FILE_BEGIN) && ReadFile(h, pOut, nSize, &nRead, NULL) && nRead == nSize;
	CloseHandle(h);
	return bOk;
}

static bool Banks_ReadAll(const std::string& abs, std::vector<unsigned char>& out, unsigned long long nCap)
{
	unsigned long long nSize = 0;
	if (!Banks_FileSize(abs, &nSize) || !nSize || nSize > nCap)
		return false;
	out.resize(static_cast<size_t>(nSize));
	return Banks_Read(abs, 0, out.data(), static_cast<DWORD>(nSize));
}

static bool Banks_NameIsPlain(const std::string& name)
{
	if (name.empty() || name.size() > MAX_BANK_NAME)
		return false;
	for (const char c : name)
	{
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
			return false;
	}
	return true;
}

//-----------------------------------------------------------------------------
// The stock project, parsed once.
//-----------------------------------------------------------------------------
struct Project_t
{
	std::vector<unsigned char> raw;
	unsigned int fileSize = 0;
	unsigned int buildTag = 0;
	unsigned long long strings = 0;
	unsigned long long entries = 0;
	unsigned int bankCount = 0;
	std::vector<std::string> languages;
};

static bool Banks_LoadProject(Project_t& prj)
{
	if (!Banks_ReadAll(Banks_Abs(kStockProjectPath), prj.raw, MAX_PROJECT_FILE) || prj.raw.size() < MPRJ_MIN_SIZE)
		return false;
	const unsigned char* const p = prj.raw.data();
	if (memcmp(p, "JRPC", 4) != 0 || Banks_U32(p, 4) != MPRJ_VERSION)
		return false;
	prj.fileSize = Banks_U32(p, MPRJ_OFF_FILESIZE);
	prj.buildTag = Banks_U32(p, MPRJ_OFF_BUILDTAG);
	prj.strings = Banks_U64(p, MPRJ_OFF_STRINGS);
	prj.entries = Banks_U64(p, MPRJ_OFF_BANKS);
	prj.bankCount = p[MPRJ_OFF_BANKCOUNT];
	const unsigned int nLangs = Banks_U32(p, MPRJ_OFF_LANGCOUNT);
	const unsigned long long langTab = Banks_U64(p, MPRJ_OFF_LANGNAMES);
	if (prj.fileSize < MPRJ_MIN_SIZE || prj.fileSize > prj.raw.size() || prj.strings >= prj.fileSize
		|| prj.bankCount == 0 || prj.entries + 8ull * prj.bankCount > prj.fileSize
		|| nLangs == 0 || nLangs > MPRJ_MAX_LANGS || langTab + 4ull * nLangs > prj.fileSize)
		return false;
	for (unsigned int i = 0; i < nLangs; ++i)
	{
		const unsigned long long off = prj.strings + Banks_U32(p, static_cast<size_t>(langTab) + 4 * i);
		if (off >= prj.fileSize)
			return false;
		const char* const psz = reinterpret_cast<const char*>(p + off);
		const size_t n = strnlen(psz, static_cast<size_t>(prj.fileSize - off));
		if (!n || n > 32 || off + n >= prj.fileSize)
			return false;
		prj.languages.emplace_back(psz, n);
	}
	return true;
}

//-----------------------------------------------------------------------------
// One bank file set under <dirRel>: header, internal name, stream, every stub.
//-----------------------------------------------------------------------------
static bool Banks_Validate(const Project_t& prj, const std::string& dirRel, const std::string& name,
	unsigned int nWantIndexLo, unsigned int nWantIndexHi, MilesBank_t* pOut)
{
	const std::string bankAbs = Banks_Abs(dirRel + name + ".mbnk");
	unsigned long long nSize = 0;
	if (!Banks_FileSize(bankAbs, &nSize))
		return false;
	unsigned char hdr[MBNK_HEADER] = {};
	if (nSize < MBNK_HEADER || nSize > MAX_BANK_FILE || !Banks_Read(bankAbs, 0, hdr, sizeof(hdr)))
	{
		S30Log("[MILES-BANK] %s%s.mbnk unreadable or oversized -- not loaded\n", dirRel.c_str(), name.c_str());
		return false;
	}
	const unsigned int nIndex = hdr[MBNK_OFF_INDEX];
	const unsigned int nFile = Banks_U32(hdr, MBNK_OFF_FILESIZE);
	const char* pszWhy = nullptr;
	if (memcmp(hdr, "KNBC", 4) != 0 || Banks_U32(hdr, 4) != MBNK_VERSION)
		pszWhy = "not a KNBC v49 bank";
	else if (nIndex < nWantIndexLo || nIndex > nWantIndexHi)
		pszWhy = "BankIndex outside its range";
	else if (Banks_U32(hdr, MBNK_OFF_BUILDTAG) != prj.buildTag)
		pszWhy = "build tag differs from audio.mprj";
	else if (!Banks_U32(hdr, MBNK_OFF_DIGEST))
		pszWhy = "zero digest";
	else if (hdr[MBNK_OFF_PATCHES] != 1 || hdr[MBNK_OFF_LANGS] != prj.languages.size() || Banks_U32(hdr, MBNK_OFF_LOCSOUNDS))
		pszWhy = "stream layout is not one base stream + per-language stubs";
	else if (nFile < MBNK_HEADER || nFile > nSize || nSize - nFile > 64)
		pszWhy = "size field does not match the file";
	if (pszWhy)
	{
		S30Log("[MILES-BANK] %s%s.mbnk: %s -- not loaded\n", dirRel.c_str(), name.c_str(), pszWhy);
		return false;
	}

	char szInternal[MAX_BANK_NAME + 2] = {};
	const unsigned long long nNameOff = Banks_U64(hdr, MBNK_OFF_NAME);
	if (nNameOff >= nFile || nFile - nNameOff < sizeof(szInternal)
		|| !Banks_Read(bankAbs, nNameOff, szInternal, sizeof(szInternal) - 1) || name != szInternal)
	{
		S30Log("[MILES-BANK] %s%s.mbnk internal name '%.38s' does not match the file -- not loaded\n",
			dirRel.c_str(), name.c_str(), szInternal);
		return false;
	}

	// The engine reads event index 0 as "no event" and traps when it has sounds.
	// Block: {u16 size, u16 stored size}, then the header action {u8 kind, u8 start count, ...}.
	unsigned int nFirst[2] = {};
	unsigned char block[6] = {};
	const unsigned long long nEventsOff = Banks_U64(hdr, MBNK_OFF_EVENTS);
	if (nEventsOff > nFile - sizeof(nFirst) || !Banks_Read(bankAbs, nEventsOff, nFirst, sizeof(nFirst))
		|| static_cast<unsigned long long>(Banks_U32(hdr, MBNK_OFF_RESIDENT)) + nFirst[1] > nFile - sizeof(block)
		|| !Banks_Read(bankAbs, static_cast<unsigned long long>(Banks_U32(hdr, MBNK_OFF_RESIDENT)) + nFirst[1], block, sizeof(block))
		|| memcmp(block, "\x18\x00\x18\x00\x1D\x00", sizeof(block)) != 0)
	{
		S30Log("[MILES-BANK] %s%s.mbnk: event 0 is not the empty event, build it again with the current sound tool -- not loaded\n",
			dirRel.c_str(), name.c_str());
		return false;
	}

	unsigned char rtsc[RTSC_SIZE] = {};
	unsigned long long nStream = 0;
	const std::string streamAbs = Banks_Abs(dirRel + name + "_stream.mstr");
	if (!Banks_FileSize(streamAbs, &nStream) || nStream < RTSC_SIZE || !Banks_Read(streamAbs, 0, rtsc, sizeof(rtsc))
		|| memcmp(rtsc, "RTSC", 4) != 0 || *reinterpret_cast<const unsigned short*>(rtsc + 6) != 0xFFFF
		|| Banks_U32(rtsc, 16) != prj.buildTag)
	{
		S30Log("[MILES-BANK] %s%s_stream.mstr missing or invalid -- not loaded\n", dirRel.c_str(), name.c_str());
		return false;
	}
	for (size_t li = 0; li < prj.languages.size(); ++li)
	{
		const std::string stub = dirRel + name + "_" + prj.languages[li] + ".mstr";
		unsigned long long nStub = 0;
		if (!Banks_FileSize(Banks_Abs(stub), &nStub) || nStub != RTSC_SIZE || !Banks_Read(Banks_Abs(stub), 0, rtsc, sizeof(rtsc))
			|| memcmp(rtsc, "RTSC", 4) != 0 || *reinterpret_cast<const unsigned short*>(rtsc + 6) != li
			|| Banks_U32(rtsc, 16) != prj.buildTag || Banks_U32(rtsc, 20) != 0)
		{
			S30Log("[MILES-BANK] %s missing or not the language stub -- bank '%s' not loaded\n", stub.c_str(), name.c_str());
			return false;
		}
	}

	pOut->name = name;
	pOut->index = nIndex;
	pOut->digest = Banks_U32(hdr, MBNK_OFF_DIGEST);
	unsigned char footer[RELOC_FOOTER] = {};
	const unsigned int nResident = Banks_U32(hdr, MBNK_OFF_RESIDENT);
	pOut->relocatable = nResident >= MBNK_HEADER + RELOC_FOOTER && nResident <= nFile
		&& Banks_Read(bankAbs, nResident - RELOC_FOOTER, footer, sizeof(footer)) && memcmp(footer + 12, "FSRL", 4) == 0;
	return true;
}

//-----------------------------------------------------------------------------
// The engine opens audio by "audio\ship\<file>"; a mod's bank set is mirrored
// there (hard link, else copy) whenever it differs from the mod's copy.
//-----------------------------------------------------------------------------
static bool Banks_Mirror(const std::string& srcRel, const std::string& dstRel)
{
	const std::string src = Banks_Abs(srcRel);
	const std::string dst = Banks_Abs(dstRel);
	unsigned long long nSrc = 0, nDst = 0;
	FILETIME tSrc = {}, tDst = {};
	if (!Banks_FileSize(src, &nSrc, &tSrc) || nSrc > MAX_BANK_FILE * 64)
		return false;
	if (Banks_FileSize(dst, &nDst, &tDst) && nDst == nSrc && CompareFileTime(&tSrc, &tDst) == 0)
		return true;
	DeleteFileA(dst.c_str());
	if (CreateHardLinkA(dst.c_str(), src.c_str(), NULL))
		return true;
	return CopyFileA(src.c_str(), dst.c_str(), FALSE) != FALSE;
}

static bool Banks_MirrorSet(const Project_t& prj, const std::string& modShipRel, const std::string& name, bool bBank)
{
	std::vector<std::string> files = { name + "_stream.mstr" };
	if (bBank)
		files.push_back(name + ".mbnk");
	for (const std::string& lang : prj.languages)
		files.push_back(name + "_" + lang + ".mstr");
	for (const std::string& f : files)
	{
		if (!Banks_Mirror(modShipRel + f, kShipRel + f))
		{
			S30Log("[MILES-BANK] could not place %s under %s -- bank '%s' not loaded\n", f.c_str(), kShipRel, name.c_str());
			return false;
		}
	}
	return true;
}

//-----------------------------------------------------------------------------
// Rewrites a loaded bank image for another index. The digest is only compared with
// the project entry this file writes, so it stays.
//-----------------------------------------------------------------------------
static bool Banks_Relocate(std::vector<unsigned char>& img, unsigned int nIndex)
{
	if (img.size() < MBNK_HEADER || nIndex > MAX_BANK_INDEX)
		return false;
	unsigned char* const p = img.data();
	const unsigned int nFile = Banks_U32(p, MBNK_OFF_FILESIZE);
	const unsigned int nResident = Banks_U32(p, MBNK_OFF_RESIDENT);
	const unsigned int nOld = p[MBNK_OFF_INDEX];
	if (nFile > img.size() || nResident > nFile || nResident < MBNK_HEADER + RELOC_FOOTER)
		return false;
	const unsigned int nTable = Banks_U32(p, nResident - 16);
	const unsigned int nCount = Banks_U32(p, nResident - 12);
	const unsigned int nBase = Banks_U32(p, nResident - 8);
	const unsigned int nSounds = Banks_U32(p, MBNK_OFF_SOUNDS);
	const unsigned int nSoundCount = Banks_U32(p, MBNK_OFF_SOUNDCOUNT);
	if (memcmp(p + nResident - 4, "FSRL", 4) != 0 || nCount > STATE_WINDOW || nTable < MBNK_HEADER
		|| nTable + 4ull * nCount > nResident - RELOC_FOOTER || nBase < nOld * STATE_WINDOW
		|| nBase > 0x3F000000 || nSounds < nResident || nSounds + 1ull * MBNK_SOUND_SIZE * nSoundCount > nFile)
		return false;

	// Modulo 2^32: a lower index moves the numbers down.
	const unsigned int nDelta = (nIndex - nOld) * STATE_WINDOW;
	for (unsigned int i = 0; i < nCount; ++i)
	{
		const unsigned int nOff = Banks_U32(p, nTable + 4 * i);
		if (nOff < nResident || nOff > nSounds - 4)
			return false;
		const unsigned int nState = Banks_U32(p, nOff);
		if (nState < nBase || nState - nBase >= STATE_WINDOW)
			return false;
		const unsigned int nMoved = nState + nDelta;
		memcpy(p + nOff, &nMoved, sizeof(nMoved));
	}
	for (unsigned int i = 0; i < nSoundCount; ++i)
		p[nSounds + MBNK_SOUND_SIZE * i + MBNK_SOUND_OWNER] = static_cast<unsigned char>(nIndex);
	const unsigned int nBytes = Banks_U32(p, MBNK_OFF_STATEBYTES) + 4 * nDelta;
	const unsigned int nNewBase = nBase + nDelta;
	memcpy(p + MBNK_OFF_STATEBYTES, &nBytes, sizeof(nBytes));
	memcpy(p + nResident - 8, &nNewBase, sizeof(nNewBase));
	p[MBNK_OFF_INDEX] = static_cast<unsigned char>(nIndex);
	return true;
}

//-----------------------------------------------------------------------------
// The mirrored file can be a hard link to the mod's own: replace the name, never
// write through it.
//-----------------------------------------------------------------------------
static bool Banks_WriteIfChanged(const std::string& abs, const std::vector<unsigned char>& data)
{
	std::vector<unsigned char> existing;
	if (Banks_ReadAll(abs, existing, MAX_PROJECT_FILE) && existing == data)
		return true;
	const std::string tmp = abs + ".tmp";
	const HANDLE h = CreateFileA(tmp.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
	if (h == INVALID_HANDLE_VALUE)
		return false;
	DWORD nWritten = 0;
	const bool bOk = WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &nWritten, NULL) && nWritten == data.size();
	CloseHandle(h);
	if (bOk && MoveFileExA(tmp.c_str(), abs.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
		return true;
	DeleteFileA(tmp.c_str());
	return false;
}

struct ModBank_t
{
	MilesBank_t bank;
	std::string dirRel;
	std::string modId;
};

static bool Banks_PlaceMod(const Project_t& prj, ModBank_t& mb, unsigned int nIndex)
{
	if (!Banks_MirrorSet(prj, mb.dirRel, mb.bank.name, nIndex == mb.bank.index))
		return false;
	if (nIndex == mb.bank.index)
		return true;
	std::vector<unsigned char> img;
	if (!Banks_ReadAll(Banks_Abs(mb.dirRel + mb.bank.name + ".mbnk"), img, MAX_BANK_FILE) || !Banks_Relocate(img, nIndex)
		|| !Banks_WriteIfChanged(Banks_Abs(kShipRel + mb.bank.name + ".mbnk"), img))
	{
		S30Log("[MILES-BANK] mod '%s' bank '%s' could not be moved to index %u -- not loaded\n",
			mb.modId.c_str(), mb.bank.name.c_str(), nIndex);
		return false;
	}
	mb.bank.index = nIndex;
	return true;
}

static void Banks_CollectMods(const Project_t& prj, std::vector<ModBank_t>& out)
{
	for (const S30Mod_t* const pMod : S30Mods_Resolved())
	{
		if (!pMod->enabled || !S30Mods_IsSafeRelativePath(pMod->basePath.c_str()))
			continue;
		std::string modShip = pMod->basePath + "audio/ship/";
		for (char& c : modShip)
			if (c == '/')
				c = '\\';
		const std::string prefix = pMod->nameSpace + "__";
		WIN32_FIND_DATAA fd = {};
		const HANDLE hFind = FindFirstFileA(Banks_Abs(modShip + "*.mbnk").c_str(), &fd);
		if (hFind == INVALID_HANDLE_VALUE)
			continue;
		int nSeen = 0;
		do
		{
			if (++nSeen > 16 || (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
				continue;
			std::string leaf = fd.cFileName;
			if (leaf.size() <= 5 || _stricmp(leaf.c_str() + leaf.size() - 5, ".mbnk") != 0)
				continue;
			const std::string name = leaf.substr(0, leaf.size() - 5);
			if (_strnicmp(name.c_str(), prefix.c_str(), prefix.size()) != 0)
				continue;
			if (!Banks_NameIsPlain(name) || name.size() <= prefix.size())
			{
				S30Log("[MILES-BANK] mod '%s' bank '%s': name must be [A-Za-z0-9_], at most %zu chars -- not loaded\n",
					pMod->id.c_str(), name.c_str(), MAX_BANK_NAME);
				continue;
			}
			MilesBank_t bank;
			if (!Banks_Validate(prj, modShip, name, CUSTOM_BANK_INDEX + 1, MAX_BANK_INDEX, &bank))
				continue;
			out.push_back({ bank, modShip, pMod->id });
		} while (FindNextFileA(hFind, &fd));
		FindClose(hFind);
	}
}

//-----------------------------------------------------------------------------
// Banks with a fixed index are placed first, then the others take what is free, in
// mod order.
//-----------------------------------------------------------------------------
static void Banks_ScanMods(const Project_t& prj, std::vector<MilesBank_t>& out)
{
	std::vector<ModBank_t> mods;
	Banks_CollectMods(prj, mods);
	const MilesBank_t* aOwner[MAX_BANK_INDEX + 1] = {};
	out.reserve(out.size() + mods.size());
	for (const bool bRelocatable : { false, true })
	{
		for (ModBank_t& mb : mods)
		{
			if (mb.bank.relocatable != bRelocatable)
				continue;
			unsigned int nIndex = mb.bank.index;
			if (aOwner[nIndex] && !bRelocatable)
			{
				S30Log("[MILES-BANK] mod '%s' bank '%s' has the fixed index %u, already used by '%s' (%s) -- not loaded; "
					"rebuild it with 'r5f sound build'\n", mb.modId.c_str(), mb.bank.name.c_str(), nIndex,
					aOwner[nIndex]->name.c_str(), aOwner[nIndex]->origin.c_str());
				continue;
			}
			if (aOwner[nIndex])
			{
				for (nIndex = CUSTOM_BANK_INDEX + 1; nIndex <= MAX_BANK_INDEX && aOwner[nIndex]; ++nIndex)
					;
				if (nIndex > MAX_BANK_INDEX)
				{
					S30Log("[MILES-BANK] mod '%s' bank '%s': all %u mod bank slots are in use -- not loaded\n",
						mb.modId.c_str(), mb.bank.name.c_str(), MAX_BANK_INDEX - CUSTOM_BANK_INDEX);
					continue;
				}
			}
			if (!Banks_PlaceMod(prj, mb, nIndex))
				continue;
			mb.bank.origin = "mod " + mb.modId;
			out.push_back(mb.bank);
			aOwner[nIndex] = &out.back();
		}
	}
}

//-----------------------------------------------------------------------------
// Patched project image: BankCount = highest index + 1, the entry table moved to
// the end of the file with every appended bank's name and digest. Slots no bank
// claims keep digest 0 and are never loaded.
//-----------------------------------------------------------------------------
static bool Banks_BuildSidecar(const Project_t& prj, const std::vector<MilesBank_t>& banks)
{
	unsigned int nCount = prj.bankCount;
	for (const MilesBank_t& b : banks)
		nCount = b.index + 1 > nCount ? b.index + 1 : nCount;

	std::vector<unsigned char> img(prj.raw.begin(), prj.raw.begin() + prj.fileSize);
	while (img.size() & 15)
		img.push_back(0);
	const unsigned long long nTable = img.size();
	img.insert(img.end(), prj.raw.begin() + static_cast<size_t>(prj.entries),
		prj.raw.begin() + static_cast<size_t>(prj.entries) + 8 * prj.bankCount);
	img.resize(static_cast<size_t>(nTable) + 8 * nCount, 0);

	const unsigned long long nEmpty = img.size();
	img.push_back(0);
	auto putEntry = [&](unsigned int idx, unsigned long long nameAbs, unsigned int digest)
	{
		const unsigned int rel = static_cast<unsigned int>(nameAbs - prj.strings);
		memcpy(img.data() + nTable + 8 * idx, &rel, 4);
		memcpy(img.data() + nTable + 8 * idx + 4, &digest, 4);
	};
	for (unsigned int i = prj.bankCount; i < nCount; ++i)
		putEntry(i, nEmpty, 0);
	for (const MilesBank_t& b : banks)
	{
		const unsigned long long nName = img.size();
		img.insert(img.end(), b.name.begin(), b.name.end());
		img.push_back(0);
		putEntry(b.index, nName, b.digest);
	}
	while (img.size() & 15)
		img.push_back(0);
	if (img.size() > 0xFFFFFFFFull)
		return false;

	const unsigned int nNewSize = static_cast<unsigned int>(img.size());
	memcpy(img.data() + MPRJ_OFF_BANKS, &nTable, sizeof(nTable));
	img[MPRJ_OFF_BANKCOUNT] = static_cast<unsigned char>(nCount);
	memcpy(img.data() + MPRJ_OFF_FILESIZE, &nNewSize, sizeof(nNewSize));
	char trailer[64] = {};
	const int nTrailer = snprintf(trailer, sizeof(trailer), "SZ %u HASH %08x END", nNewSize, Banks_U32(prj.raw.data(), MPRJ_OFF_DIGEST));
	img.insert(img.end(), trailer, trailer + nTrailer);

	return Banks_WriteIfChanged(Banks_Abs(kSidecarRel), img);
}

static bool Banks_StockOnly(void)
{
	return strstr(GetCommandLineA(), "-sdk_miles_stock") != nullptr;
}

static void Banks_Resolve(void)
{
	std::lock_guard<std::mutex> lk(s_mtx);
	if (s_bResolved)
		return;
	s_bResolved = true;

	if (Banks_StockOnly())
	{
		S30Log("[MILES-BANK] -sdk_miles_stock: stock banks only\n");
		return;
	}
	Project_t prj;
	if (!Banks_LoadProject(prj))
	{
		S30Log("[MILES-BANK] %s is not the JRPC v%u project this build expects -- stock banks only\n", kStockProjectPath, MPRJ_VERSION);
		return;
	}
	if (prj.bankCount != 1)
	{
		S30Log("[MILES-BANK] audio.mprj declares %u banks, expected the stock 1 -- stock banks only\n", prj.bankCount);
		return;
	}

	std::vector<MilesBank_t> banks;
	MilesBank_t custom;
	if (Banks_Validate(prj, kShipRel, kCustomBank, CUSTOM_BANK_INDEX, CUSTOM_BANK_INDEX, &custom))
	{
		custom.origin = "install";
		banks.push_back(custom);
	}
	else
		S30Log("[MILES-BANK] no usable %s%s.mbnk -- Flowstate custom sounds are off\n", kShipRel, kCustomBank);
	Banks_ScanMods(prj, banks);

	if (banks.empty())
		return;
	if (!Banks_BuildSidecar(prj, banks))
	{
		S30Log("[MILES-BANK] could not write %s -- stock banks only\n", kSidecarRel);
		return;
	}
	s_banks = banks;
	s_bSidecarReady = true;
	for (const MilesBank_t& b : s_banks)
		S30Log("[MILES-BANK] bank '%s' index %u digest %08x (%s)\n", b.name.c_str(), b.index, b.digest, b.origin.c_str());
}

//-----------------------------------------------------------------------------
static __int64 __fastcall h_ProjectLoad(__int64 hDriver, const char* pszPath, const char* pszLanguage, const char* pszRoot)
{
	if (pszPath && (pszPath == s_pszEngineProjectPath || _stricmp(pszPath, kStockProjectPath) == 0))
	{
		Banks_Resolve();
		if (s_bSidecarReady)
		{
			S30Log("[MILES-BANK] project served from %s (%zu extra banks)\n", kSidecarRel, s_banks.size());
			return v_ProjectLoad(hDriver, kSidecarRel, pszLanguage, pszRoot);
		}
	}
	return v_ProjectLoad(hDriver, pszPath, pszLanguage, pszRoot);
}

static __int64 __fastcall h_LoadBankList(char* pBankList, __int64 a2, __int64 a3, __int64 a4)
{
	const __int64 result = v_LoadBankList(pBankList, a2, a3, a4);
	if (!pBankList)
		return result;

	// The project open always precedes the list; a list without it gets nothing,
	// because a bank the loaded project does not declare would index past its table.
	std::lock_guard<std::mutex> lk(s_mtx);
	if (!s_bSidecarReady)
		return result;

	unsigned int* const pCount = reinterpret_cast<unsigned int*>(pBankList + BANK_COUNT_OFF);
	for (const MilesBank_t& b : s_banks)
	{
		const unsigned int nCount = *pCount > BANK_LIST_CAP ? BANK_LIST_CAP : *pCount;
		bool bListed = false;
		for (unsigned int i = 0; i < nCount; ++i)
			bListed |= _stricmp(pBankList + static_cast<size_t>(i) * BANK_NAME_STRIDE, b.name.c_str()) == 0;
		if (bListed)
			continue;
		if (nCount >= BANK_LIST_CAP)
		{
			S30Log("[MILES-BANK] bank list full (%u) -- '%s' not appended\n", nCount, b.name.c_str());
			break;
		}
		char* const pSlot = pBankList + static_cast<size_t>(nCount) * BANK_NAME_STRIDE;
		memset(pSlot, 0, BANK_NAME_STRIDE);
		memcpy(pSlot, b.name.c_str(), b.name.size());
		*pCount = nCount + 1;
		S30Log("[MILES-BANK] appended '%s' (index %u) count=%u\n", b.name.c_str(), b.index, nCount + 1);
	}
	return result;
}

//-----------------------------------------------------------------------------
// Purpose: give every added bank its own id
// The engine finds the bank of an event by id and takes the first match. Bank files all
// carry the stock id, so without this the events of an added bank name stock events.
//-----------------------------------------------------------------------------
static void __fastcall h_BuildEventTable(void)
{
	const unsigned long long nBanks = *reinterpret_cast<const unsigned long long*>(s_pSoundState + SOUND_STATE_BANK_COUNT);
	const char* const* const ppBanks = reinterpret_cast<const char* const*>(s_pSoundState + SOUND_STATE_BANKS);
	unsigned int nChanged = 0;
	for (unsigned long long i = 0; i < nBanks && i < BANK_LIST_CAP; ++i)
	{
		if (!ppBanks[i])
			continue;
		unsigned char* const pImage = *reinterpret_cast<unsigned char* const*>(ppBanks[i] + BANK_HANDLE_IMAGE);
		if (!pImage || memcmp(pImage, "KNBC", 4) != 0 || !pImage[MBNK_OFF_INDEX])
			continue;
		unsigned int nId = 0;
		memcpy(&nId, "KNAB", sizeof(nId));
		nId ^= static_cast<unsigned int>(pImage[MBNK_OFF_INDEX]) << 24;
		memcpy(pImage + MBNK_OFF_ID, &nId, sizeof(nId));
		++nChanged;
	}
	S30Log("[MILES-BANK] %u of %llu banks have their own event ids\n", nChanged, nBanks);
	v_BuildEventTable();
}

//-----------------------------------------------------------------------------
static bool MilesBanks_Attach(const char* pszWhat, void** ppTarget, void* pHook)
{
	const unsigned long long nRva = static_cast<unsigned long long>(S30Pattern_Rva(*ppTarget));
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	DetourAttach(ppTarget, pHook);
	const LONG nError = DetourTransactionCommit();
	S30Log("[MILES-BANK] %s 0x%llX %s\n", pszWhat, nRva, nError == NO_ERROR ? "hooked" : "FAILED");
	return nError == NO_ERROR;
}

bool S30MilesBanks_Install(void)
{
	int nList = 0, nCall = 0, nTable = 0;
	uint8_t* const pList = S30Pattern_FindUnique(s_pszPatternBankList, &nList);
	uint8_t* const pCall = S30Pattern_FindUnique(s_pszPatternProjectLoadCall, &nCall);
	uint8_t* const pTable = S30Pattern_FindUnique(s_pszPatternEventTable, &nTable);
	if (!pList || !pCall || !pTable || memcmp(pTable + EVENT_TABLE_LEA_STATE, "\x4C\x8D\x25", 3) != 0)
	{
		S30Log("[MILES-BANK] bank list (%d) / project load site (%d) / event table (%d) unresolved -- Flowstate banks disabled\n",
			nList, nCall, nTable);
		return false;
	}
	int32_t nRel = 0;
	memcpy(&nRel, pTable + EVENT_TABLE_LEA_STATE + 3, sizeof(nRel));
	s_pSoundState = reinterpret_cast<const char*>(pTable + EVENT_TABLE_LEA_STATE + 7 + nRel);
	v_BuildEventTable = reinterpret_cast<BuildEventTable_t>(pTable);
	memcpy(&nRel, pCall + PROJECT_CALL_LEA_RDX + 3, sizeof(nRel));
	const char* const pszPath = reinterpret_cast<const char*>(pCall + PROJECT_CALL_LEA_RDX + 7 + nRel);
	memcpy(&nRel, pCall + PROJECT_CALL_E8 + 1, sizeof(nRel));
	uint8_t* const pProjectLoad = pCall + PROJECT_CALL_E8 + 5 + nRel;
	const uintptr_t base = S30Image_Base();
	const auto* const pNt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + reinterpret_cast<const IMAGE_DOS_HEADER*>(base)->e_lfanew);
	const uintptr_t pathAddr = reinterpret_cast<uintptr_t>(pszPath);
	if (pCall[PROJECT_CALL_E8] != 0xE8 || pathAddr < base
		|| pathAddr + sizeof(kStockProjectPath) > base + pNt->OptionalHeader.SizeOfImage
		|| memcmp(pszPath, kStockProjectPath, sizeof(kStockProjectPath)) != 0)
	{
		S30Log("[MILES-BANK] project load site does not load %s -- Flowstate banks disabled\n", kStockProjectPath);
		return false;
	}
	s_pszEngineProjectPath = pszPath;
	v_LoadBankList = reinterpret_cast<LoadBankList_t>(pList);
	v_ProjectLoad = reinterpret_cast<ProjectLoad_t>(pProjectLoad);
	if (!MilesBanks_Attach("event table", reinterpret_cast<void**>(&v_BuildEventTable), reinterpret_cast<void*>(h_BuildEventTable)))
		return false;
	const bool bProject = MilesBanks_Attach("project load", reinterpret_cast<void**>(&v_ProjectLoad), reinterpret_cast<void*>(h_ProjectLoad));
	if (!bProject)
		return false;
	return MilesBanks_Attach("bank list", reinterpret_cast<void**>(&v_LoadBankList), reinterpret_cast<void*>(h_LoadBankList));
}
