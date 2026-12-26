#include "engine_mod_hooks.h"
#include "thirdparty/detours/include/detours.h"
#include "thirdparty/detours/include/idetour.h"
#include <string.h>
#include <stdio.h>

void (*g_pfnEngineModGuard)(bool bEnter) = nullptr;

static void* s_moduleBase = nullptr;
static uint32_t s_moduleSize = 0;
static EngineModHooksLogFn s_logFn = nullptr;
static void (*s_faultFn)(const FlowstateEngineMod*, const char*) = nullptr;

static void LogText(int32_t level, const FlowstateEngineMod* self, const char* text)
{
	if (s_logFn)
		s_logFn(level, self ? self->id : "", text);
}

static void LogFmt(int32_t level, const FlowstateEngineMod* self, const char* fmt, ...)
{
	char buf[512];
	va_list ap;
	va_start(ap, fmt);
	_vsnprintf_s(buf, sizeof(buf), _TRUNCATE, fmt, ap);
	va_end(ap);
	LogText(level, self, buf);
}

void EngineModHooks_SetContext(void* moduleBase, uint32_t moduleSize, EngineModHooksLogFn logFn,
	void (*faultFn)(const FlowstateEngineMod* self, const char* what))
{
	s_moduleBase = moduleBase;
	s_moduleSize = moduleSize;
	s_logFn = logFn;
	s_faultFn = faultFn;
}

//-----------------------------------------------------------------------------
// Pattern scanning
//-----------------------------------------------------------------------------
struct PatByte_t
{
	uint8_t value;
	uint8_t wild;
};

static bool ParsePattern(const char* pattern, PatByte_t* out, uint32_t maxLen, uint32_t& outLen)
{
	outLen = 0;
	if (!pattern || !out || maxLen == 0)
		return false;
	const char* p = pattern;
	while (*p && outLen < maxLen)
	{
		while (*p == ' ' || *p == '\t')
			++p;
		if (!*p)
			break;
		if (p[0] == '?' && p[1] == '?')
		{
			out[outLen].value = 0;
			out[outLen].wild = 1;
			++outLen;
			p += 2;
			if (*p && *p != ' ' && *p != '\t')
				return false;
			continue;
		}
		if (p[0] == '?')
		{
			out[outLen].value = 0;
			out[outLen].wild = 1;
			++outLen;
			++p;
			if (*p && *p != ' ' && *p != '\t')
				return false;
			continue;
		}
		unsigned int hi = 0;
		unsigned int lo = 0;
		if (sscanf_s(p, "%1x", &hi) != 1)
			return false;
		++p;
		if (!*p || *p == ' ' || *p == '\t')
			return false;
		if (sscanf_s(p, "%1x", &lo) != 1)
			return false;
		++p;
		out[outLen].value = (uint8_t)((hi << 4) | lo);
		out[outLen].wild = 0;
		++outLen;
		if (*p && *p != ' ' && *p != '\t')
			return false;
	}
	return outLen > 0;
}

static bool ScanRange(const void* baseIn, uint32_t spanIn, const void*& base, uint32_t& span)
{
	base = baseIn ? baseIn : s_moduleBase;
	span = spanIn ? spanIn : s_moduleSize;
	if (!base || span == 0 || span > 256u * 1024u * 1024u)
		return false;
	const uintptr_t start = (uintptr_t)base;
	if (start > UINTPTR_MAX - span)
		return false;
	MEMORY_BASIC_INFORMATION mbi;
	if (!VirtualQuery(base, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
		return false;
	return true;
}

static bool MatchAt(const uint8_t* p, const PatByte_t* pat, uint32_t len)
{
	for (uint32_t i = 0; i < len; ++i)
	{
		if (!pat[i].wild && p[i] != pat[i].value)
			return false;
	}
	return true;
}

void* EngineModHooks_FindPattern(void* baseIn, uint32_t spanIn, const char* pattern)
{
	PatByte_t pat[256];
	uint32_t len = 0;
	if (!ParsePattern(pattern, pat, 256, len))
		return nullptr;
	const void* base = nullptr;
	uint32_t span = 0;
	if (!ScanRange(baseIn, spanIn, base, span) || span < len)
		return nullptr;
	const uint8_t* p = (const uint8_t*)base;
	const uint32_t last = span - len;
	for (uint32_t i = 0; i <= last; ++i)
	{
		if (MatchAt(p + i, pat, len))
			return (void*)(p + i);
	}
	return nullptr;
}

int32_t EngineModHooks_FindAll(void* baseIn, uint32_t spanIn, const char* pattern, void** out, int32_t max)
{
	if (!out || max <= 0)
		return 0;
	if (max > 64)
		max = 64;
	PatByte_t pat[256];
	uint32_t len = 0;
	if (!ParsePattern(pattern, pat, 256, len))
		return 0;
	const void* base = nullptr;
	uint32_t span = 0;
	if (!ScanRange(baseIn, spanIn, base, span) || span < len)
		return 0;
	const uint8_t* p = (const uint8_t*)base;
	const uint32_t last = span - len;
	int32_t count = 0;
	for (uint32_t i = 0; i <= last && count < max; ++i)
	{
		if (MatchAt(p + i, pat, len))
		{
			out[count++] = (void*)(p + i);
			i += len - 1;
		}
	}
	return count;
}

void* EngineModHooks_RvaToPtr(void* baseIn, uint32_t rva)
{
	const uint8_t* base = baseIn ? (const uint8_t*)baseIn : (const uint8_t*)s_moduleBase;
	if (!base)
		return nullptr;
	if (!baseIn && rva >= s_moduleSize)
		return nullptr;
	return (void*)(base + rva);
}

//-----------------------------------------------------------------------------
// Patching (recorded per mod, overlapping patches refused)
//-----------------------------------------------------------------------------
struct PatchRec_t
{
	bool used;
	const FlowstateEngineMod* owner;
	void* target;
	uint32_t len;
	uint8_t oldBytes[64];
};

static PatchRec_t s_patches[256];

static bool RangeOverlap(const void* a, uint32_t an, const void* b, uint32_t bn)
{
	const uintptr_t sa = (uintptr_t)a;
	const uintptr_t sb = (uintptr_t)b;
	return sa < sb + bn && sb < sa + an;
}

int32_t EngineModHooks_Patch(const FlowstateEngineMod* self, void* target, const uint8_t* expect, const uint8_t* bytes, uint32_t len, const char* name)
{
	if (!self || !target || !expect || !bytes || len == 0 || len > 64)
		return FLOWSTATE_ENGINE_BADARG;
	MEMORY_BASIC_INFORMATION mbi;
	if (!VirtualQuery(target, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
		return FLOWSTATE_ENGINE_ERR;
	for (int i = 0; i < 256; ++i)
	{
		if (!s_patches[i].used)
			continue;
		if (!RangeOverlap(target, len, s_patches[i].target, s_patches[i].len))
			continue;
		const char* other = s_patches[i].owner ? s_patches[i].owner->id : "?";
		const char* me = self->id ? self->id : "?";
		LogFmt(FLOWSTATE_ENGINE_LOG_WARN, self, "patch refused: %s and %s overlap at %p", me, other, target);
		return FLOWSTATE_ENGINE_REFUSED;
	}
	if (memcmp(target, expect, len) != 0)
	{
		LogFmt(FLOWSTATE_ENGINE_LOG_WARN, self, "patch refused: expected bytes differ at %p (%s)", target, name ? name : "");
		return FLOWSTATE_ENGINE_REFUSED;
	}
	int slot = -1;
	for (int i = 0; i < 256; ++i)
	{
		if (!s_patches[i].used)
		{
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return FLOWSTATE_ENGINE_FULL;
	DWORD oldProt = 0;
	if (!VirtualProtect(target, len, PAGE_EXECUTE_READWRITE, &oldProt))
		return FLOWSTATE_ENGINE_ERR;
	memcpy(s_patches[slot].oldBytes, target, len);
	memcpy(target, bytes, len);
	VirtualProtect(target, len, oldProt, &oldProt);
	FlushInstructionCache(GetCurrentProcess(), target, len);
	s_patches[slot].used = true;
	s_patches[slot].owner = self;
	s_patches[slot].target = target;
	s_patches[slot].len = len;
	return FLOWSTATE_ENGINE_OK;
}

void* EngineModHooks_AllocNear(const FlowstateEngineMod* self, const void* target, uint32_t size)
{
	(void)self;
	if (!target || size == 0 || size > 1024u * 1024u)
		return nullptr;
	const uintptr_t t = (uintptr_t)target;
	const uintptr_t gran = 0x10000;
	const uintptr_t low = (t > 0x80000000ULL) ? (t - 0x70000000ULL) : gran;
	const uintptr_t high = (UINTPTR_MAX - t > 0x70000000ULL) ? (t + 0x70000000ULL) : (UINTPTR_MAX - gran);
	const uintptr_t start = (t & ~(gran - 1));
	for (uintptr_t delta = gran; delta < 0x70000000ULL; delta += gran)
	{
		const uintptr_t cands[2] = { start + delta, start - delta >= low ? start - delta : 0 };
		for (int k = 0; k < 2; ++k)
		{
			const uintptr_t c = cands[k];
			if (!c || c < low || c > high || c + size < c || c + size > high)
				continue;
			MEMORY_BASIC_INFORMATION mbi;
			if (!VirtualQuery((const void*)c, &mbi, sizeof(mbi)) || mbi.State != MEM_FREE)
				continue;
			void* p = VirtualAlloc((void*)c, size, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
			if (p)
				return p;
		}
	}
	return nullptr;
}

static void RestoreOwnerPatches(const FlowstateEngineMod* self)
{
	for (int i = 0; i < 256; ++i)
	{
		PatchRec_t& r = s_patches[i];
		if (!r.used || r.owner != self)
			continue;
		DWORD oldProt = 0;
		if (VirtualProtect(r.target, r.len, PAGE_EXECUTE_READWRITE, &oldProt))
		{
			memcpy(r.target, r.oldBytes, r.len);
			VirtualProtect(r.target, r.len, oldProt, &oldProt);
			FlushInstructionCache(GetCurrentProcess(), r.target, r.len);
		}
		r.used = false;
	}
}

//-----------------------------------------------------------------------------
// Hooks: one owner per target with a chain of detours
//-----------------------------------------------------------------------------
static const int kMaxOwners = 128;
static const int kMaxSlots = 32;

struct HookSlot_t
{
	bool used;
	void* detour;
	void** nextVar;
	void* nextTarget;
	void* prevNextVar;
	const FlowstateEngineMod* owner;
	char name[48];
};

enum
{
	OWNER_INLINE = 0,
	OWNER_SLOT = 1
};

struct HookOwner_t
{
	bool used;
	int kind;
	void* key;
	void** slot;
	void* original;
	void* stub;
	void* sdkTailNext;
	bool sdkLinked;
	HookSlot_t slots[kMaxSlots];
	int count;
};

static HookOwner_t s_owners[kMaxOwners];

static void* ReadHead(const HookOwner_t& o)
{
	if (o.kind == OWNER_SLOT)
		return InterlockedCompareExchangePointer(o.slot, nullptr, nullptr);
	if (o.stub)
		return InterlockedCompareExchangePointer((PVOID volatile*)((uint8_t*)o.stub + 6), nullptr, nullptr);
	return nullptr;
}

// Vtables and import tables sit in read-only pages.
static bool WriteSlot(void** slot, void* value)
{
	DWORD oldProt = 0;
	if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &oldProt))
		return false;
	InterlockedExchangePointer(slot, value);
	VirtualProtect(slot, sizeof(*slot), oldProt, &oldProt);
	return true;
}

static bool WriteHead(HookOwner_t& o, void* target)
{
	if (o.kind == OWNER_SLOT)
		return WriteSlot(o.slot, target);
	if (o.stub)
		InterlockedExchangePointer((PVOID volatile*)((uint8_t*)o.stub + 6), target);
	return true;
}

static void* AllocStub(void* target)
{
	void* mem = VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
	if (!mem)
		return nullptr;
	uint8_t* p = (uint8_t*)mem;
	p[0] = 0xFF;
	p[1] = 0x25;
	p[2] = 0;
	p[3] = 0;
	p[4] = 0;
	p[5] = 0;
	memcpy(p + 6, &target, sizeof(target));
	FlushInstructionCache(GetCurrentProcess(), p, 32);
	return mem;
}

static HookOwner_t* FindOwner(void* key)
{
	for (int i = 0; i < kMaxOwners; ++i)
	{
		if (s_owners[i].used && s_owners[i].key == key)
			return &s_owners[i];
	}
	return nullptr;
}

static bool FindImportSlot(void* moduleBase, const char* importedModule, const char* importedName, void*** outSlot, void** outOriginal)
{
	if (!moduleBase || !importedModule || !importedName || !outSlot)
		return false;
	const uint8_t* b = (const uint8_t*)moduleBase;
	const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)b;
	if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < (LONG)sizeof(IMAGE_DOS_HEADER))
		return false;
	const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(b + dos->e_lfanew);
	if (nt->Signature != IMAGE_NT_SIGNATURE)
		return false;
	const IMAGE_DATA_DIRECTORY* dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dir->VirtualAddress || !dir->Size)
		return false;
	const IMAGE_IMPORT_DESCRIPTOR* imp = (const IMAGE_IMPORT_DESCRIPTOR*)(b + dir->VirtualAddress);
	for (int guard = 0; guard < 1024 && imp->Name; ++guard, ++imp)
	{
		const char* dll = (const char*)(b + imp->Name);
		if (_stricmp(dll, importedModule) != 0)
		{
			char withExt[72];
			_snprintf_s(withExt, sizeof(withExt), _TRUNCATE, "%s.dll", importedModule);
			if (_stricmp(dll, withExt) != 0)
				continue;
		}
		if (!imp->OriginalFirstThunk && !imp->FirstThunk)
			return false;
		const IMAGE_THUNK_DATA64* orig = (const IMAGE_THUNK_DATA64*)(b + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
		IMAGE_THUNK_DATA64* iat = (IMAGE_THUNK_DATA64*)(b + imp->FirstThunk);
		for (int g = 0; g < 65536 && orig[g].u1.AddressOfData; ++g)
		{
			if (IMAGE_SNAP_BY_ORDINAL64(orig[g].u1.Ordinal))
				continue;
			const IMAGE_IMPORT_BY_NAME* byName = (const IMAGE_IMPORT_BY_NAME*)(b + orig[g].u1.AddressOfData);
			const char* fname = (const char*)byName->Name;
			if (strcmp(fname, importedName) != 0)
				continue;
			*outSlot = (void**)&iat[g].u1.Function;
			if (outOriginal)
				*outOriginal = (void*)iat[g].u1.Function;
			return true;
		}
		return false;
	}
	return false;
}

static HookOwner_t* NewOwner(int kind, void* key)
{
	for (int i = 0; i < kMaxOwners; ++i)
	{
		if (s_owners[i].used)
			continue;
		memset(&s_owners[i], 0, sizeof(s_owners[i]));
		s_owners[i].used = true;
		s_owners[i].kind = kind;
		s_owners[i].key = key;
		return &s_owners[i];
	}
	return nullptr;
}

// The stub must already lead to the original when the target starts jumping to it,
// or a call from another thread would loop between the two.
static bool AttachInlineOwner(HookOwner_t& o, const FlowstateEngineMod* self, const char* name)
{
	o.kind = OWNER_INLINE;
	void* const stub = AllocStub(o.key);
	if (!stub)
		return false;
	void** const head = (void**)((uint8_t*)stub + 6);
	if (Detour_TargetClaimed(o.key) && Detour_AppendRuntimeHook(o.key, stub, &o.sdkTailNext, head))
	{
		o.stub = stub;
		o.original = o.sdkTailNext;
		o.sdkLinked = true;
		LogFmt(FLOWSTATE_ENGINE_LOG_INFO, self, "hook %s runs after the SDK's own hook at %p", name ? name : "", o.key);
		return true;
	}
	// The registry keeps &o.original, so it has to outlive this call.
	o.original = o.key;
	PDETOUR_TRAMPOLINE tramp = nullptr;
	DetourTransactionBegin();
	DetourUpdateThread(GetCurrentThread());
	if (DetourAttachEx(&o.original, stub, &tramp, nullptr, nullptr) != NO_ERROR || !tramp)
	{
		DetourTransactionAbort();
		VirtualFree(stub, 0, MEM_RELEASE);
		return false;
	}
	*head = tramp;
	if (DetourTransactionCommit() != NO_ERROR)
		return false;
	o.stub = stub;
	InterlockedExchangePointer(head, o.original);
	o.sdkLinked = false;
	return true;
}

// Stubs are never freed: another thread may be inside one.
static void DetachOwner(HookOwner_t& o)
{
	if (o.kind == OWNER_SLOT)
	{
		if (o.slot)
			WriteSlot(o.slot, o.original);
	}
	else if (o.stub)
	{
		if (o.sdkLinked)
			Detour_RemoveRuntimeHook(o.key, o.stub);
		else
		{
			DetourTransactionBegin();
			DetourUpdateThread(GetCurrentThread());
			DetourDetach(&o.original, o.stub);
			DetourTransactionCommit();
		}
	}
	memset(&o, 0, sizeof(o));
}

static int32_t AddHookToOwner(HookOwner_t& o, const FlowstateEngineMod* self, void* detour, void** next, const char* name)
{
	if (!detour || !next)
		return FLOWSTATE_ENGINE_BADARG;
	for (int i = 0; i < kMaxSlots; ++i)
	{
		if (o.slots[i].used && o.slots[i].detour == detour && o.slots[i].nextVar == next)
			return FLOWSTATE_ENGINE_BADARG;
	}
	if (o.count >= kMaxSlots)
		return FLOWSTATE_ENGINE_FULL;
	if (o.count == 0)
	{
		*next = o.original;
		if (!WriteHead(o, detour))
			return FLOWSTATE_ENGINE_ERR;
		o.slots[0].used = true;
		o.slots[0].detour = detour;
		o.slots[0].nextVar = next;
		o.slots[0].nextTarget = o.original;
		o.slots[0].prevNextVar = nullptr;
		o.slots[0].owner = self;
		strncpy_s(o.slots[0].name, name ? name : "", _TRUNCATE);
		o.count = 1;
		return FLOWSTATE_ENGINE_OK;
	}
	// Tail is the last slot in the owner chain; find it by following nextVar targets.
	int tail = -1;
	void* cur = ReadHead(o);
	for (int guard = 0; guard < kMaxSlots && cur; ++guard)
	{
		int found = -1;
		for (int i = 0; i < kMaxSlots; ++i)
		{
			if (o.slots[i].used && o.slots[i].detour == cur)
			{
				found = i;
				break;
			}
		}
		if (found < 0)
			break;
		tail = found;
		cur = InterlockedCompareExchangePointer(o.slots[found].nextVar, nullptr, nullptr);
	}
	if (tail < 0)
		return FLOWSTATE_ENGINE_ERR;
	int slot = -1;
	for (int i = 0; i < kMaxSlots; ++i)
	{
		if (!o.slots[i].used)
		{
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return FLOWSTATE_ENGINE_FULL;
	// Set before the link: another thread can enter the detour the moment it is linked.
	void* const oldTailNext = o.slots[tail].nextTarget;
	*next = oldTailNext;
	if (InterlockedCompareExchangePointer(o.slots[tail].nextVar, detour, oldTailNext) != oldTailNext)
		return FLOWSTATE_ENGINE_ERR;
	o.slots[tail].nextTarget = detour;
	HookSlot_t& s = o.slots[slot];
	s.used = true;
	s.detour = detour;
	s.nextVar = next;
	s.nextTarget = oldTailNext;
	s.prevNextVar = o.slots[tail].nextVar;
	s.owner = self;
	strncpy_s(s.name, name ? name : "", _TRUNCATE);
	o.count++;
	return FLOWSTATE_ENGINE_OK;
}

static int32_t RemoveHookFromOwner(HookOwner_t& o, const FlowstateEngineMod* self, void* detour)
{
	int idx = -1;
	for (int i = 0; i < kMaxSlots; ++i)
	{
		if (o.slots[i].used && o.slots[i].detour == detour && (!self || o.slots[i].owner == self))
		{
			idx = i;
			break;
		}
	}
	if (idx < 0)
		return FLOWSTATE_ENGINE_NOTFOUND;
	HookSlot_t& s = o.slots[idx];
	void* after = s.nextVar ? InterlockedCompareExchangePointer(s.nextVar, nullptr, nullptr) : nullptr;
	int prev = -1;
	if (s.prevNextVar)
	{
		for (int i = 0; i < kMaxSlots; ++i)
		{
			if (o.slots[i].used && o.slots[i].nextVar == s.prevNextVar && o.slots[i].detour != detour)
			{
				prev = i;
				break;
			}
		}
	}
	if (prev >= 0)
	{
		o.slots[prev].nextTarget = after;
		InterlockedExchangePointer(o.slots[prev].nextVar, after);
		// The next slot now follows prev.
		for (int i = 0; i < kMaxSlots; ++i)
		{
			if (o.slots[i].used && i != idx && o.slots[i].detour == after)
				o.slots[i].prevNextVar = o.slots[prev].nextVar;
		}
	}
	else
	{
		WriteHead(o, after);
		for (int i = 0; i < kMaxSlots; ++i)
		{
			if (o.slots[i].used && i != idx && o.slots[i].detour == after)
				o.slots[i].prevNextVar = nullptr;
		}
	}
	memset(&s, 0, sizeof(s));
	o.count--;
	// An inline target keeps its entry jump, now leading straight to the original: taking the
	// jump out would rewrite code another thread may be running.
	if (o.count == 0 && o.kind == OWNER_SLOT)
		DetachOwner(o);
	return FLOWSTATE_ENGINE_OK;
}

int32_t EngineModHooks_HookAdd(const FlowstateEngineMod* self, void* target, void* detour, void** next, const char* name)
{
	if (!self || !target || !detour || !next)
		return FLOWSTATE_ENGINE_BADARG;
	MEMORY_BASIC_INFORMATION mbi;
	if (!VirtualQuery(target, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT)
		return FLOWSTATE_ENGINE_ERR;
	HookOwner_t* o = FindOwner(target);
	if (!o)
	{
		o = NewOwner(OWNER_INLINE, target);
		if (!o)
			return FLOWSTATE_ENGINE_FULL;
		if (!AttachInlineOwner(*o, self, name))
		{
			memset(o, 0, sizeof(*o));
			return FLOWSTATE_ENGINE_ERR;
		}
	}
	return AddHookToOwner(*o, self, detour, next, name);
}

int32_t EngineModHooks_HookVTable(const FlowstateEngineMod* self, void* vtable, int32_t index, void* detour, void** next, const char* name)
{
	if (!self || !vtable || index < 0 || index > 255 || !detour || !next)
		return FLOWSTATE_ENGINE_BADARG;
	void** slot = &((void**)vtable)[index];
	if (!*slot)
		return FLOWSTATE_ENGINE_ERR;
	HookOwner_t* o = FindOwner(slot);
	if (!o)
	{
		o = NewOwner(OWNER_SLOT, slot);
		if (!o)
			return FLOWSTATE_ENGINE_FULL;
		o->slot = slot;
		o->original = *slot;
	}
	return AddHookToOwner(*o, self, detour, next, name);
}

int32_t EngineModHooks_HookImport(const FlowstateEngineMod* self, const wchar_t* module, const char* importedModule, const char* importedName, void* detour, void** next, const char* name)
{
	if (!self || !importedModule || !importedName || !detour || !next)
		return FLOWSTATE_ENGINE_BADARG;
	void* moduleBase = s_moduleBase;
	if (module && module[0])
		moduleBase = (void*)GetModuleHandleW(module);
	if (!moduleBase)
		return FLOWSTATE_ENGINE_NOTFOUND;
	void** slot = nullptr;
	void* original = nullptr;
	if (!FindImportSlot(moduleBase, importedModule, importedName, &slot, &original) || !slot || !original)
		return FLOWSTATE_ENGINE_NOTFOUND;
	HookOwner_t* o = FindOwner(slot);
	if (!o)
	{
		o = NewOwner(OWNER_SLOT, slot);
		if (!o)
			return FLOWSTATE_ENGINE_FULL;
		o->slot = slot;
		o->original = original;
	}
	return AddHookToOwner(*o, self, detour, next, name);
}

int32_t EngineModHooks_HookRemove(const FlowstateEngineMod* self, void* target, void* detour)
{
	if (!self || !target || !detour)
		return FLOWSTATE_ENGINE_BADARG;
	HookOwner_t* o = FindOwner(target);
	if (!o)
		return FLOWSTATE_ENGINE_NOTFOUND;
	return RemoveHookFromOwner(*o, self, detour);
}

void EngineModHooks_RemoveOwner(const FlowstateEngineMod* self)
{
	if (!self)
		return;
	RestoreOwnerPatches(self);
	EngineModHooks_RemoveOwnerEvents(self);
	for (int i = 0; i < kMaxOwners; ++i)
	{
		HookOwner_t& o = s_owners[i];
		if (!o.used)
			continue;
		for (int guard = 0; guard < kMaxSlots; ++guard)
		{
			bool found = false;
			for (int s = 0; s < kMaxSlots; ++s)
			{
				if (o.slots[s].used && o.slots[s].owner == self)
				{
					RemoveHookFromOwner(o, self, o.slots[s].detour);
					found = true;
					break;
				}
			}
			if (!found || !s_owners[i].used)
				break;
		}
	}
}

//-----------------------------------------------------------------------------
// SDK function name lookup
//-----------------------------------------------------------------------------
struct SdkName_t
{
	char name[80];
	void* addr;
};

static SdkName_t s_sdkNames[2048];
static int s_nSdkNames = 0;
static void (*s_pfnNameSource)(void) = nullptr;

void EngineModHooks_SetNameSource(void (*pfnFill)(void))
{
	s_pfnNameSource = pfnFill;
}

static bool SensitiveName(const char* name)
{
	static const char* const banned[] = {
		"auth", "anticheat", "anti_cheat", "tamper", "trust", "key", "token", "secret",
		"rcon", "ban", "stats", "ebisu", "license", "entitlement", "signature", "serial",
		"hwid", "steam", "origin", "online", "identity", "spire", "cheat"
	};
	char low[80];
	size_t n = 0;
	for (; name && name[n] && n + 1 < sizeof(low); ++n)
		low[n] = (name[n] >= 'A' && name[n] <= 'Z') ? (char)(name[n] - 'A' + 'a') : name[n];
	low[n] = 0;
	for (const char* word : banned)
	{
		if (strstr(low, word))
			return true;
	}
	return false;
}

void EngineModHooks_NoteSdkFunction(const char* name, const void* addr)
{
	if (!name || !name[0] || !addr || SensitiveName(name))
		return;
	const size_t n = strlen(name);
	if (n >= sizeof(s_sdkNames[0].name))
		return;
	for (int i = 0; i < s_nSdkNames; ++i)
	{
		if (strcmp(s_sdkNames[i].name, name) == 0)
		{
			s_sdkNames[i].addr = (void*)addr;
			return;
		}
	}
	if (s_nSdkNames >= 2048)
		return;
	memcpy(s_sdkNames[s_nSdkNames].name, name, n + 1);
	s_sdkNames[s_nSdkNames].addr = (void*)addr;
	++s_nSdkNames;
}

void* EngineModHooks_FindSdkFunction(const char* name)
{
	if (!name)
		return nullptr;
	if (s_pfnNameSource)
	{
		void (*const pfnFill)(void) = s_pfnNameSource;
		s_pfnNameSource = nullptr;
		pfnFill();
	}
	for (int i = 0; i < s_nSdkNames; ++i)
	{
		if (strcmp(s_sdkNames[i].name, name) == 0)
			return s_sdkNames[i].addr;
	}
	return nullptr;
}

//-----------------------------------------------------------------------------
// Events
//-----------------------------------------------------------------------------
struct EventSlot_t
{
	bool used;
	const FlowstateEngineMod* owner;
	FlowstateEngineEventFn fn;
	void* user;
};

static EventSlot_t s_events[FLOWSTATE_ENGINE_EV_COUNT][64];
static volatile LONG s_nEvents[FLOWSTATE_ENGINE_EV_COUNT];

int32_t EngineModHooks_AddEvent(const FlowstateEngineMod* self, int32_t eventId, FlowstateEngineEventFn fn, void* user)
{
	if (!self || !fn || eventId < 0 || eventId >= FLOWSTATE_ENGINE_EV_COUNT)
		return FLOWSTATE_ENGINE_BADARG;
	for (int i = 0; i < 64; ++i)
	{
		if (!s_events[eventId][i].used)
		{
			s_events[eventId][i].used = true;
			s_events[eventId][i].owner = self;
			s_events[eventId][i].fn = fn;
			s_events[eventId][i].user = user;
			InterlockedIncrement(&s_nEvents[eventId]);
			return FLOWSTATE_ENGINE_OK;
		}
	}
	return FLOWSTATE_ENGINE_FULL;
}

int32_t EngineModHooks_RemoveEvent(const FlowstateEngineMod* self, int32_t eventId, FlowstateEngineEventFn fn)
{
	if (!self || !fn || eventId < 0 || eventId >= FLOWSTATE_ENGINE_EV_COUNT)
		return FLOWSTATE_ENGINE_BADARG;
	for (int i = 0; i < 64; ++i)
	{
		if (s_events[eventId][i].used && s_events[eventId][i].owner == self && s_events[eventId][i].fn == fn)
		{
			s_events[eventId][i].used = false;
			InterlockedDecrement(&s_nEvents[eventId]);
			return FLOWSTATE_ENGINE_OK;
		}
	}
	return FLOWSTATE_ENGINE_NOTFOUND;
}

void EngineModHooks_DispatchEvent(int32_t eventId, void* a, void* b, const FlowstateEngineMod* only)
{
	if (eventId < 0 || eventId >= FLOWSTATE_ENGINE_EV_COUNT || !s_nEvents[eventId])
		return;
	EventSlot_t snap[64];
	memcpy(snap, s_events[eventId], sizeof(snap));
	for (int i = 0; i < 64; ++i)
	{
		if (!snap[i].used || !snap[i].fn || (only && snap[i].owner != only))
			continue;
		const FlowstateEngineMod* owner = snap[i].owner;
		const FlowstateEngineEventFn fn = snap[i].fn;
		void* user = snap[i].user;
		bool faulted = false;
		if (g_pfnEngineModGuard)
			g_pfnEngineModGuard(true);
		__try
		{
			fn(user, eventId, a, b);
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			faulted = true;
		}
		if (g_pfnEngineModGuard)
			g_pfnEngineModGuard(false);
		if (faulted)
		{
			LogFmt(FLOWSTATE_ENGINE_LOG_WARN, owner, "event callback faulted (event %d)", eventId);
			if (s_faultFn)
				s_faultFn(owner, "event callback fault");
		}
	}
}

void EngineModHooks_RemoveOwnerEvents(const FlowstateEngineMod* self)
{
	if (!self)
		return;
	for (int e = 0; e < FLOWSTATE_ENGINE_EV_COUNT; ++e)
	{
		for (int i = 0; i < 64; ++i)
		{
			if (!s_events[e][i].used || s_events[e][i].owner != self)
				continue;
			s_events[e][i].used = false;
			InterlockedDecrement(&s_nEvents[e]);
		}
	}
}

void EngineModHooks_Reset(void)
{
	s_moduleBase = nullptr;
	s_moduleSize = 0;
	s_logFn = nullptr;
	s_faultFn = nullptr;
	for (int i = 0; i < 256; ++i)
		s_patches[i].used = false;
	for (int i = 0; i < kMaxOwners; ++i)
	{
		if (s_owners[i].used)
			DetachOwner(s_owners[i]);
	}
	memset(s_owners, 0, sizeof(s_owners));
	memset(s_sdkNames, 0, sizeof(s_sdkNames));
	s_nSdkNames = 0;
	memset(s_events, 0, sizeof(s_events));
	memset((void*)s_nEvents, 0, sizeof(s_nEvents));
}
