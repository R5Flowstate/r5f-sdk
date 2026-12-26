#include "core/stdafx.h"
#include "pluginsystem/pluginhost.h"
#include "cafe_plugin/cafe_plugin.h"
#include "engine/server/server.h"
#include "engine/client/client.h"
#include "common/netmessages.h"
#include "tier1/bitbuf.h"

static const uint32_t kMagic = 0x31474C50u;
static const int kQueue = 256;
static const int kQueuePerSlot = 32;
static const double kMsgRate = 32.0;
static const double kMsgCap = 64.0;
static const double kByteRate = 16384.0;
static const double kByteCap = 16384.0;
static const double kOutMsgRate = 32.0;
static const double kOutMsgCap = 32.0;
static const double kOutByteRate = 16384.0;
static const double kOutByteCap = 8192.0;
static const double kOutAllMsgRate = 64.0;
static const double kOutAllMsgCap = 32.0;
static const double kOutAllByteRate = 32768.0;
static const double kOutAllByteCap = 16384.0;

struct CafeNetFrame
{
	uint32_t idHash;
	uint32_t prefix;
	int32_t slot;
	uint32_t gen;
	uint16_t len;
	uint8_t data[CAFE_NET_MAX];
};

struct CafeBucket
{
	double tokens;
	double bytes;
	uint64_t lastMs;
	uint8_t init;
};

static SRWLOCK s_lock = SRWLOCK_INIT;
static SRWLOCK s_outLock = SRWLOCK_INIT;
static CafeNetFrame s_q[kQueue];
static int s_head = 0;
static int s_count = 0;
static CafeBucket s_bucket[MAX_PLAYERS];
static CafeBucket s_outBucket[MAX_PLAYERS];
static CafeBucket s_outAll;
// A slot's generation moves when its client leaves; older queued frames are dropped.
static uint32_t s_slotGen[MAX_PLAYERS];
static int s_slotQueued[MAX_PLAYERS];
static const uint8_t* s_pRead = NULL;
static uint32_t s_nRead = 0;
static int s_nDraining = 0;
static volatile LONG s_nDrops = 0;
static volatile LONG s_nLogged = 0;
static volatile LONG64 s_nNextLog = 0;

static void NoteDrop(void)
{
	InterlockedIncrement(&s_nDrops);
	const ULONGLONG now = GetTickCount64();
	if ((LONG64)now < s_nNextLog)
		return;
	const LONG64 prev = s_nNextLog;
	if (InterlockedCompareExchange64(&s_nNextLog, (LONG64)(now + 5000), prev) != prev)
		return;
	const long delta = (long)(s_nDrops - s_nLogged);
	s_nLogged = s_nDrops;
	Warning(eDLL_T::ENGINE, "[PLUGIN] net dropped %ld\n", delta);
}

static void Refill(CafeBucket* b, uint64_t now, double msgRate, double msgCap, double byteRate, double byteCap)
{
	if (!b->init)
	{
		b->init = 1;
		b->tokens = msgCap;
		b->bytes = byteCap;
		b->lastMs = now;
		return;
	}
	uint64_t dt = (now >= b->lastMs) ? (now - b->lastMs) : 0;
	if (dt > 10000)
		dt = 10000;
	b->lastMs = now;
	const double sec = (double)dt / 1000.0;
	b->tokens += sec * msgRate;
	if (b->tokens > msgCap)
		b->tokens = msgCap;
	b->bytes += sec * byteRate;
	if (b->bytes > byteCap)
		b->bytes = byteCap;
}

static bool Take(CafeBucket* b, uint32_t nBytes)
{
	if (b->tokens < 1.0)
		return false;
	if (b->bytes < (double)nBytes)
		return false;
	b->tokens -= 1.0;
	b->bytes -= (double)nBytes;
	return true;
}

static void Ingest(uint32_t idHash, uint32_t prefix, const uint8_t* data, uint32_t len, int slot)
{
	if (len > CAFE_NET_MAX || (len && !data) || slot < 0 || slot >= MAX_PLAYERS)
	{
		NoteDrop();
		return;
	}
	if (!PluginHost_FindNet(idHash, prefix))
	{
		NoteDrop();
		return;
	}
	AcquireSRWLockExclusive(&s_lock);
	CafeBucket* b = &s_bucket[slot];
	Refill(b, GetTickCount64(), kMsgRate, kMsgCap, kByteRate, kByteCap);
	if (s_count >= kQueue || s_slotQueued[slot] >= kQueuePerSlot || !Take(b, len))
	{
		ReleaseSRWLockExclusive(&s_lock);
		NoteDrop();
		return;
	}
	const int i = (s_head + s_count) % kQueue;
	CafeNetFrame* f = &s_q[i];
	f->idHash = idHash;
	f->prefix = prefix;
	f->slot = slot;
	f->gen = s_slotGen[slot];
	f->len = (uint16_t)len;
	if (len)
		memcpy(f->data, data, len);
	s_count++;
	s_slotQueued[slot]++;
	ReleaseSRWLockExclusive(&s_lock);
}

static int ClientSlot(CClient* pClient)
{
	if (!pClient || !g_pServer)
		return -1;
	int nMax = g_pServer->GetMaxClients();
	if (nMax > MAX_PLAYERS)
		nMax = MAX_PLAYERS;
	if (nMax < 0)
		nMax = 0;
	for (int i = 0; i < nMax; ++i)
	{
		if (g_pServer->GetClient(i) == pClient)
			return i;
	}
	return -1;
}

void PluginNet_OfferBits(bf_read* in, CClient* pClient)
{
	if (!in || in->GetNumBitsLeft() < 80)
	{
		NoteDrop();
		return;
	}
	const uint32_t idHash = in->ReadUBitLong(32);
	const uint32_t prefix = in->ReadUBitLong(32);
	const unsigned len = in->ReadUBitLong(16);
	if (len > CAFE_NET_MAX || in->GetNumBitsLeft() < (ssize_t)len * 8)
	{
		NoteDrop();
		return;
	}
	uint8_t tmp[CAFE_NET_MAX];
	if (len && !in->ReadBytes(tmp, (int)len))
	{
		NoteDrop();
		return;
	}
	Ingest(idHash, prefix, tmp, len, ClientSlot(pClient));
}

void PluginNet_Drain(void)
{
	if (s_nDraining)
		return;
	s_nDraining = 1;
	int blocked = 0;
	for (int n = 0; n < kQueue; ++n)
	{
		CafeNetFrame local;
		AcquireSRWLockExclusive(&s_lock);
		if (s_count <= 0)
		{
			ReleaseSRWLockExclusive(&s_lock);
			break;
		}
		local = s_q[s_head];
		CafePluginRec* p = PluginHost_FindNet(local.idHash, local.prefix);
		if (p && p->depth > 0)
		{
			CafeNetFrame held = local;
			s_head = (s_head + 1) % kQueue;
			s_count--;
			const int tail = (s_head + s_count) % kQueue;
			s_q[tail] = held;
			s_count++;
			++blocked;
			const int queued = s_count;
			ReleaseSRWLockExclusive(&s_lock);
			if (blocked >= queued)
				break;
			continue;
		}
		s_head = (s_head + 1) % kQueue;
		s_count--;
		s_slotQueued[local.slot]--;
		const bool stale = local.gen != s_slotGen[local.slot];
		ReleaseSRWLockExclusive(&s_lock);
		blocked = 0;
		if (!p || stale)
		{
			NoteDrop();
			continue;
		}
		s_pRead = local.data;
		s_nRead = local.len;
		PluginHost_Call(p, CAFE_CB_NET, local.slot, 0);
		s_pRead = NULL;
		s_nRead = 0;
	}
	s_nDraining = 0;
}

static int32_t NetRead(void* buf, uint32_t cap)
{
	if (!s_pRead && s_nRead == 0)
		return 0;
	if (cap == 0)
		return (int32_t)s_nRead;
	if (!buf || cap < s_nRead)
		return CAFE_ERR;
	if (s_nRead)
		memcpy(buf, s_pRead, s_nRead);
	return (int32_t)s_nRead;
}

static int32_t NetSend(int32_t slot, const void* data, uint32_t len)
{
	if (len > CAFE_NET_MAX)
		return CAFE_BADARG;
	if (len && !data)
		return CAFE_BADARG;
	CafePluginRec* p = PluginHost_Current();
	if (!p)
		return CAFE_DENIED;
	if (!g_pServer)
		return CAFE_ERR;
	int nMax = g_pServer->GetMaxClients();
	if (nMax > MAX_PLAYERS)
		nMax = MAX_PLAYERS;
	if (slot < 0 || slot >= nMax)
		return CAFE_BADARG;
	CClient* c = g_pServer->GetClient(slot);
	if (!c || !c->IsActive() || c->IsFakeClient() || !c->GetNetChan())
		return CAFE_NOTFOUND;

	const uint64_t now = GetTickCount64();
	AcquireSRWLockExclusive(&s_outLock);
	Refill(&s_outBucket[slot], now, kOutMsgRate, kOutMsgCap, kOutByteRate, kOutByteCap);
	Refill(&s_outAll, now, kOutAllMsgRate, kOutAllMsgCap, kOutAllByteRate, kOutAllByteCap);
	CafeBucket* one = &s_outBucket[slot];
	const bool room = one->tokens >= 1.0 && s_outAll.tokens >= 1.0 && one->bytes >= (double)len && s_outAll.bytes >= (double)len;
	if (room)
	{
		one->tokens -= 1.0;
		s_outAll.tokens -= 1.0;
		one->bytes -= (double)len;
		s_outAll.bytes -= (double)len;
	}
	ReleaseSRWLockExclusive(&s_outLock);
	if (!room)
		return CAFE_FULL;

	NET_ScriptMessage msg;
	msg.InitWrite();
	msg.m_bIsTyped = false;
	msg.SetReliable(false);
	msg.m_DataOut.WriteLong((long)kMagic);
	msg.m_DataOut.WriteLong((long)PluginHost_Fnv1a32(p->id));
	msg.m_DataOut.WriteLong((long)PluginHost_ArtifactPrefix(p->sha));
	msg.m_DataOut.WriteShort((int)len);
	if (len)
		msg.m_DataOut.WriteBytes(data, (int)len);
	if (msg.m_DataOut.IsOverflowed())
		return CAFE_ERR;
	if (!c->SendNetMsgEx(&msg, false, false, false))
		return CAFE_ERR;
	return CAFE_OK;
}

static void NetDropSlot(int32_t slot)
{
	if (slot < 0 || slot >= MAX_PLAYERS)
		return;
	AcquireSRWLockExclusive(&s_lock);
	s_slotGen[slot]++;
	s_bucket[slot].init = 0;
	ReleaseSRWLockExclusive(&s_lock);
	AcquireSRWLockExclusive(&s_outLock);
	s_outBucket[slot].init = 0;
	ReleaseSRWLockExclusive(&s_outLock);
}

static void NetReset(void)
{
	AcquireSRWLockExclusive(&s_lock);
	s_head = 0;
	s_count = 0;
	memset(s_slotQueued, 0, sizeof(s_slotQueued));
	s_pRead = NULL;
	s_nRead = 0;
	ReleaseSRWLockExclusive(&s_lock);
}

static struct CafeNetReg
{
	CafeNetReg(void)
	{
		PluginHost_SetNetOps(NetSend, NetRead, NetReset, PluginNet_Drain);
		PluginHost_SetNetDropSlot(NetDropSlot);
	}
} s_cafeNetReg;
