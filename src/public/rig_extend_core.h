#ifndef PUBLIC_RIG_EXTEND_CORE_H
#define PUBLIC_RIG_EXTEND_CORE_H
//=============================================================================//
//
// Purpose: append or substitute sequences on a resident animrig's list at
// virtual-model build time. Shared by every engine that hooks the group binder.
//
// Rows, one per line: "<rig guid> <seq guid> <name>" appends, "<rig guid>
// <seq guid> =<resident guid> <name>" replaces the resident entry that carries
// the same asset name. platform/rig_extend.txt may do both; a mod file
// (mod.vdf "RigExtend") may only append, and every head it appends must be
// named "~animseq/<namespace>/<dirs>/<name>.rseq".
//
// The rig blob's transition tables index this list and autolayers binary-search
// it by asset name, so entries only go on the sorted tail or substitute in
// place. Both engines append the same rows, so the sequence indices the server
// networks match the client's; each rig logs a name hash to prove it.
//
// The list lives as long as the rig header, but the appended heads belong to
// other paks. A host that reports head publish/remove events (OnPublished /
// OnRemoved) gets a list that never holds a freed head: a removed head is
// replaced in place by a resident one, so the list keeps its length and order,
// and comes back when its pak loads again. A rig header that changes (reloaded
// or rebound by its pak) is extended again at its next bind.
//
//=============================================================================//
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#define RIG_EXTEND_MAX_SEQS_PER_RIG 4096
#define RIG_EXTEND_MAX_ROWS_PER_FILE 8192

// The rig header's sequence list: count at +0x12 (u16) or +0x14 (u32), heads at +0x18.
// An aseq head is { void* data; const char* name; ... }.
struct RigExtendHost_t
{
	void* (*pfnFindHead)(uint64_t guid);
	void (*pfnMsg)(const char* pszFormat, ...);
	void (*pfnWarn)(const char* pszFormat, ...);
	bool bCount32;
};

// "~animseq/<namespace>/<dirs>/<name>.rseq": the file stem stays the name scripts look up.
inline bool RigExtend_IsModSeqName(const char* const pszName, const char* const pszNameSpace)
{
	static const char s_szPrefix[] = "~animseq/";
	static const char s_szSuffix[] = ".rseq";
	const size_t nPrefix = sizeof(s_szPrefix) - 1;
	const size_t nSuffix = sizeof(s_szSuffix) - 1;
	if (!pszName || !pszNameSpace || !pszNameSpace[0])
		return false;

	const size_t nNs = strlen(pszNameSpace);
	const size_t nLen = strnlen(pszName, 256);
	if (nLen >= 256 || nLen <= nPrefix + nNs + 1 + nSuffix || _strnicmp(pszName, s_szPrefix, nPrefix)
		|| _strnicmp(pszName + nPrefix, pszNameSpace, nNs) || pszName[nPrefix + nNs] != '/'
		|| _stricmp(pszName + nLen - nSuffix, s_szSuffix))
		return false;

	for (const char* p = pszName + nPrefix; *p; ++p)
	{
		if (*p == '\\' || (*p == '/' && p[1] == '/') || (*p == '.' && p != pszName + nLen - nSuffix))
			return false;
	}
	return pszName[nLen - nSuffix - 1] != '/';
}

class CRigExtend
{
public:
	explicit CRigExtend(const RigExtendHost_t& host) : m_host(host) {}

	// pszNameSpace null: the platform manifest (substitutes allowed, names unchecked).
	void AddFile(const char* const pszPath, const char* const pszNameSpace, const bool bRequired)
	{
		FILE* const f = fopen(pszPath, "r");
		if (!f)
		{
			if (bRequired)
				m_host.pfnWarn("[RIG-EXTEND] %s is missing\n", pszPath);
			return;
		}

		std::lock_guard<std::mutex> lock(m_mutex);
		const int nSource = static_cast<int>(m_sources.size());
		m_sources.push_back(pszNameSpace ? pszNameSpace : "");

		char line[512];
		int nRows = 0, nSubs = 0, nRefused = 0;
		while (fgets(line, sizeof(line), f) && nRows < RIG_EXTEND_MAX_ROWS_PER_FILE)
		{
			if (line[0] == '#')
				continue;
			unsigned long long rigGuid = 0, seqGuid = 0, oldGuid = 0;
			const int nFields = sscanf(line, "%llx %llx =%llx", &rigGuid, &seqGuid, &oldGuid);
			if (nFields < 2 || !rigGuid || !seqGuid || (nFields == 3 && !oldGuid))
				continue;
			if (nFields == 3 && pszNameSpace)
			{
				++nRefused;
				continue;
			}

			Rig_t& rig = FindOrAddRig(rigGuid);
			std::vector<Seq_t>& list = nFields == 3 ? rig.subs : rig.seqs;
			if (list.size() < RIG_EXTEND_MAX_SEQS_PER_RIG)
			{
				list.push_back({ seqGuid, nSource });
				m_wanted.emplace(seqGuid, false);
			}
			nSubs += nFields == 3;
			++nRows;
		}
		fclose(f);

		m_host.pfnMsg("[RIG-EXTEND] %s: %d rows (%d substitutes) over %zu rigs\n", pszPath, nRows, nSubs, m_rigs.size());
		if (nRefused)
			m_host.pfnWarn("[RIG-EXTEND] %s: %d substitute rows refused (a mod may only append)\n", pszPath, nRefused);
	}

	// From here on heads come from OnPublished/OnRemoved, seeded with what is resident now.
	// The host must already report every event when it calls this.
	void TrackHeads(void)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		for (const auto& wanted : m_wanted)
		{
			void* const pHead = m_host.pfnFindHead(wanted.first);
			if (pHead && m_heads.find(wanted.first) == m_heads.end())
				m_heads[wanted.first] = pHead;
		}
		m_bTracked = true;
	}

	bool IsTracked(void) const { return m_bTracked; }

	// A head was published, or its contents replaced in place.
	void OnPublished(const uint64_t guid, void* const pHead)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		const auto wanted = m_wanted.find(guid);
		if (wanted == m_wanted.end() || !pHead)
			return;
		m_heads[guid] = pHead;
		if (wanted->second)
			return;
		for (Rig_t& rig : m_rigs)
		{
			if (rig.nStandIns)
				Refill(rig, &guid);
		}
	}

	// A head is about to be freed. Called before the memory goes.
	void OnRemoved(const uint64_t guid, void* const pHead)
	{
		std::lock_guard<std::mutex> lock(m_mutex);
		const auto wanted = m_wanted.find(guid);
		if (wanted == m_wanted.end())
			return;
		const auto it = m_heads.find(guid);
		if (it != m_heads.end() && it->second == pHead)
			m_heads.erase(it);

		for (Rig_t& rig : m_rigs)
		{
			if (wanted->second)
			{
				// The rig header itself goes; the list stays readable until the header is freed.
				if (rig.guid == guid && rig.pHead == pHead)
					Reset(rig);
				continue;
			}
			if (!rig.pMine)
				continue;
			int nNow = 0;
			for (Slot_t& slot : rig.slots)
			{
				if (!slot.bLive || slot.guid != guid || rig.pMine[slot.index] != pHead)
					continue;
				rig.pMine[slot.index] = slot.pStandIn;
				slot.bLive = false;
				++nNow;
			}
			if (!nNow)
				continue;
			if (!rig.nStandIns)
			{
				m_host.pfnMsg("[RIG-EXTEND] rig 0x%016llX: an appended sequence left with its pak; resident stand-ins until it loads again\n",
					static_cast<unsigned long long>(rig.guid));
			}
			rig.nStandIns += nNow;
		}
	}

	void Apply(void* const pRigHead)
	{
		if (!pRigHead)
			return;

		std::lock_guard<std::mutex> lock(m_mutex);
		for (Rig_t& rig : m_rigs)
		{
			if (rig.pHead == pRigHead || FindHead(rig.guid) == pRigHead)
			{
				Bind(rig, static_cast<char*>(pRigHead));
				return;
			}
		}
	}

private:
	struct Seq_t
	{
		uint64_t guid;
		int nSource;
	};

	struct Found_t
	{
		void* pHead;
		uint64_t guid;
	};

	// One entry of the installed list that holds a head from another pak.
	struct Slot_t
	{
		size_t index;
		uint64_t guid;
		void* pStandIn; // resident head that takes the slot while the guid is gone
		bool bLive;
	};

	struct Rig_t
	{
		uint64_t guid;
		std::vector<Seq_t> seqs;
		std::vector<Seq_t> subs;
		void* pHead;       // header the state below belongs to
		void** pOrig;      // the header's own list
		size_t origCount;
		void** pMine;      // installed list, or null
		std::vector<Slot_t> slots;
		int nStandIns;
		size_t resolved;
		bool partial;
		bool settled;      // nothing to install on this header
	};

	static const size_t kRetiredKeep = 16;

	static const char* SeqName(const void* const pHead)
	{
		const char* const psz = *reinterpret_cast<const char* const*>(static_cast<const char*>(pHead) + 8);
		return psz ? psz : "";
	}

	static uint32_t NameHash(void* const* const ppHeads, const size_t nCount)
	{
		uint32_t h = 2166136261u;
		for (size_t i = 0; i < nCount; ++i)
		{
			for (const char* p = SeqName(ppHeads[i]); *p; ++p)
				h = (h ^ static_cast<uint8_t>(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p)) * 16777619u;
			h = (h ^ '\n') * 16777619u;
		}
		return h;
	}

	Rig_t& FindOrAddRig(const uint64_t guid)
	{
		for (Rig_t& rig : m_rigs)
		{
			if (rig.guid == guid)
				return rig;
		}
		m_rigs.push_back({ guid, {}, {}, nullptr, nullptr, 0, nullptr, {}, 0, 0, false, false });
		m_wanted[guid] = true;
		return m_rigs.back();
	}

	void* FindHead(const uint64_t guid) const
	{
		if (!m_bTracked)
			return m_host.pfnFindHead(guid);
		const auto it = m_heads.find(guid);
		return it == m_heads.end() ? nullptr : it->second;
	}

	size_t ListCount(const char* const pHdr) const
	{
		return m_host.bCount32 ? *reinterpret_cast<const uint32_t*>(pHdr + 0x14) : *reinterpret_cast<const uint16_t*>(pHdr + 0x12);
	}

	// An installed list may still be read through a header the engine is tearing down.
	void Retire(void** const pList)
	{
		m_retired.push_back(pList);
		while (m_retired.size() > kRetiredKeep)
		{
			free(m_retired.front());
			m_retired.erase(m_retired.begin());
		}
	}

	// Forgets the header; never writes to it, it may already be gone.
	void Reset(Rig_t& rig)
	{
		if (rig.pMine)
			Retire(rig.pMine);
		rig.pHead = nullptr;
		rig.pOrig = nullptr;
		rig.origCount = 0;
		rig.pMine = nullptr;
		rig.slots.clear();
		rig.nStandIns = 0;
		rig.resolved = 0;
		rig.partial = false;
		rig.settled = false;
	}

	void Bind(Rig_t& rig, char* const pHdr)
	{
		void** const pCur = *reinterpret_cast<void***>(pHdr + 0x18);
		const bool bSame = rig.pHead == pHdr && (rig.pMine ? pCur == rig.pMine : pCur == rig.pOrig);
		if (!bSame)
		{
			Reset(rig);
			rig.pHead = pHdr;
			rig.pOrig = pCur;
			rig.origCount = ListCount(pHdr);
		}

		if (rig.pMine)
		{
			if (rig.nStandIns)
				Refill(rig, nullptr);
			if (rig.nStandIns || !rig.partial)
				return;
		}
		else if (rig.settled)
			return;
		Build(rig, pHdr);
	}

	// Puts resident heads back into stand-in slots; pGuid limits it to one guid.
	void Refill(Rig_t& rig, const uint64_t* const pGuid)
	{
		if (!rig.pMine)
			return;
		for (Slot_t& slot : rig.slots)
		{
			if (slot.bLive || (pGuid && slot.guid != *pGuid))
				continue;
			void* const pHead = FindHead(slot.guid);
			if (!pHead || !*static_cast<void**>(pHead))
				continue;
			rig.pMine[slot.index] = pHead;
			slot.bLive = true;
			--rig.nStandIns;
		}
		if (!rig.nStandIns)
			m_host.pfnMsg("[RIG-EXTEND] rig 0x%016llX: every appended sequence is resident again\n", static_cast<unsigned long long>(rig.guid));
	}

	// Collects the resident heads for a row list; rows a mod owns must carry its namespace.
	int Resolve(const uint64_t rigGuid, const std::vector<Seq_t>& rows, std::vector<Found_t>& out)
	{
		int nMissing = 0;
		for (const Seq_t& row : rows)
		{
			void* const pHead = FindHead(row.guid);
			if (!pHead || !*static_cast<void**>(pHead))
			{
				++nMissing;
				continue;
			}
			const std::string& ns = m_sources[row.nSource];
			if (!ns.empty() && !RigExtend_IsModSeqName(SeqName(pHead), ns.c_str()))
			{
				m_host.pfnWarn("[RIG-EXTEND] rig 0x%016llX: '%s' is not named ~animseq/%s/.../*.rseq -- refused\n",
					static_cast<unsigned long long>(rigGuid), SeqName(pHead), ns.c_str());
				continue;
			}
			out.push_back({ pHead, row.guid });
		}
		return nMissing;
	}

	// A rig bound before every listed head is resident gets what is there now and stays
	// partial; a later bind rebuilds it from the header's own list.
	void Build(Rig_t& rig, char* const pHdr)
	{
		std::vector<Found_t> heads;
		std::vector<Found_t> subHeads;
		const int nMissing = Resolve(rig.guid, rig.seqs, heads);
		const int nSubMissing = Resolve(rig.guid, rig.subs, subHeads);

		const size_t resolved = heads.size() + subHeads.size();
		if (resolved == 0 || (rig.pMine && resolved <= rig.resolved))
			return;
		if (nMissing)
		{
			m_host.pfnWarn("[RIG-EXTEND] rig 0x%016llX: %d of %zu sequences not resident, appending %zu (rebuilt when the rest arrive)\n",
				static_cast<unsigned long long>(rig.guid), nMissing, rig.seqs.size(), heads.size());
		}
		if (nSubMissing)
		{
			m_host.pfnWarn("[RIG-EXTEND] rig 0x%016llX: %d of %zu substitutes not resident\n",
				static_cast<unsigned long long>(rig.guid), nSubMissing, rig.subs.size());
		}

		void** const pOld = rig.pOrig;
		const size_t oldCount = rig.origCount;
		// A stand-in for an appended head is the last resident one: it keeps the sort order.
		if (!pOld || !oldCount || oldCount + heads.size() > 0xFFFF)
		{
			m_host.pfnWarn("[RIG-EXTEND] rig 0x%016llX: cannot grow (%zu -> %zu)\n",
				static_cast<unsigned long long>(rig.guid), oldCount, oldCount + heads.size());
			rig.settled = !rig.pMine;
			return;
		}

		// A guid the stock paks already own resolves to the stock head, whose name lacks
		// the '~' prefix and cannot follow the resident list.
		std::stable_sort(heads.begin(), heads.end(), [](const Found_t& a, const Found_t& b)
		{
			return _stricmp(SeqName(a.pHead), SeqName(b.pHead)) < 0;
		});
		const char* pszPrev = SeqName(pOld[oldCount - 1]);
		size_t nKept = 0;
		for (const Found_t& found : heads)
		{
			const char* const pszName = SeqName(found.pHead);
			if (!*pszName || _stricmp(pszPrev, pszName) >= 0)
			{
				m_host.pfnWarn("[RIG-EXTEND] rig 0x%016llX: '%s' does not sort after '%s' -- skipped\n",
					static_cast<unsigned long long>(rig.guid), pszName, pszPrev);
				continue;
			}
			heads[nKept++] = found;
			pszPrev = pszName;
		}
		heads.resize(nKept);

		const size_t newCount = oldCount + heads.size();
		void** const pNew = static_cast<void**>(malloc(newCount * sizeof(void*)));
		if (!pNew)
			return;
		memcpy(pNew, pOld, oldCount * sizeof(void*));

		std::vector<Slot_t> slots;
		for (size_t i = 0; i < heads.size(); ++i)
		{
			pNew[oldCount + i] = heads[i].pHead;
			slots.push_back({ oldCount + i, heads[i].guid, pOld[oldCount - 1], true });
		}

		size_t nSubstituted = 0;
		for (const Found_t& found : subHeads)
		{
			const char* const pszName = SeqName(found.pHead);
			size_t i = 0;
			while (i < oldCount && _stricmp(SeqName(pOld[i]), pszName) != 0)
				++i;
			if (i == oldCount)
			{
				m_host.pfnWarn("[RIG-EXTEND] rig 0x%016llX: substitute '%s' has no resident entry -- skipped\n",
					static_cast<unsigned long long>(rig.guid), pszName);
				continue;
			}
			pNew[i] = found.pHead;
			slots.push_back({ i, found.guid, pOld[i], true });
			++nSubstituted;
		}

		if (heads.empty() && !nSubstituted)
		{
			free(pNew);
			rig.settled = !rig.pMine;
			return;
		}

		if (rig.pMine)
			Retire(rig.pMine);
		*reinterpret_cast<void***>(pHdr + 0x18) = pNew;
		if (m_host.bCount32)
			*reinterpret_cast<uint32_t*>(pHdr + 0x14) = static_cast<uint32_t>(newCount);
		else
			*reinterpret_cast<uint16_t*>(pHdr + 0x12) = static_cast<uint16_t>(newCount);

		rig.pMine = pNew;
		rig.slots.swap(slots);
		rig.nStandIns = 0;
		rig.resolved = resolved;
		rig.partial = nMissing || nSubMissing;

		// 16-bit lists keep their external-sequence count at +0x10; appended heads shift those indices.
		const unsigned nExternal = m_host.bCount32 ? 0u : *reinterpret_cast<const uint16_t*>(pHdr + 0x10);
		m_host.pfnMsg("[RIG-EXTEND] rig 0x%016llX: %zu resident (%zu substituted) + %zu appended = %zu sequences, %u external, names %08x/%08x%s\n",
			static_cast<unsigned long long>(rig.guid), oldCount, nSubstituted, heads.size(), newCount, nExternal,
			NameHash(pOld, oldCount), NameHash(pNew, newCount), rig.partial ? " (partial)" : "");
	}

	RigExtendHost_t m_host;
	std::vector<Rig_t> m_rigs;
	std::vector<std::string> m_sources;
	// Every guid the rows name; true for a rig.
	std::unordered_map<uint64_t, bool> m_wanted;
	std::unordered_map<uint64_t, void*> m_heads;
	std::vector<void**> m_retired;
	bool m_bTracked = false;
	std::mutex m_mutex;
};

#endif // PUBLIC_RIG_EXTEND_CORE_H
