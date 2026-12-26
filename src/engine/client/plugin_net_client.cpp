#include "core/stdafx.h"
#include "pluginsystem/pluginhost.h"
#include "cafe_plugin/cafe_plugin.h"
#include "engine/net.h"
#include "tier1/bitbuf.h"

static const uint32_t kMagic = 0x31474C50u;
static const int kQueue = 256;
static const int kOutQueue = 32;
static const double kMsgRate = 64.0;
static const double kMsgCap = 128.0;

struct CafeNetFrame
{
	uint32_t idHash;
	uint32_t prefix;
	uint16_t len;
	uint8_t data[CAFE_NET_MAX];
};

struct CafeNetOut
{
	uint16_t len;
	uint8_t data[14 + CAFE_NET_MAX];
};

struct CafeBucket
{
	double tokens;
	uint64_t lastMs;
	uint8_t init;
};

static SRWLOCK s_inLock = SRWLOCK_INIT;
static SRWLOCK s_outLock = SRWLOCK_INIT;
static CafeNetFrame s_q[kQueue];
static int s_head = 0;
static int s_count = 0;
static CafeNetOut s_out[kOutQueue];
static int s_outHead = 0;
static int s_outCount = 0;
static CafeBucket s_bucket;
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

static void Refill(CafeBucket* b, uint64_t now)
{
	if (!b->init)
	{
		b->init = 1;
		b->tokens = kMsgCap;
		b->lastMs = now;
		return;
	}
	uint64_t dt = (now >= b->lastMs) ? (now - b->lastMs) : 0;
	if (dt > 10000)
		dt = 10000;
	b->lastMs = now;
	const double sec = (double)dt / 1000.0;
	b->tokens += sec * kMsgRate;
	if (b->tokens > kMsgCap)
		b->tokens = kMsgCap;
}

static void PutU32(uint8_t* d, uint32_t v)
{
	d[0] = (uint8_t)v;
	d[1] = (uint8_t)(v >> 8);
	d[2] = (uint8_t)(v >> 16);
	d[3] = (uint8_t)(v >> 24);
}

static void PutU16(uint8_t* d, uint32_t v)
{
	d[0] = (uint8_t)v;
	d[1] = (uint8_t)(v >> 8);
}

void PluginNet_CountDrop(void)
{
	NoteDrop();
}

void PluginNet_Ingest(uint32_t idHash, uint32_t prefix, const uint8_t* data, uint32_t len)
{
	if (len > CAFE_NET_MAX || (len && !data))
	{
		NoteDrop();
		return;
	}
	if (!PluginHost_FindNet(idHash, prefix))
	{
		NoteDrop();
		return;
	}
	AcquireSRWLockExclusive(&s_inLock);
	Refill(&s_bucket, GetTickCount64());
	if (s_bucket.tokens < 1.0)
	{
		ReleaseSRWLockExclusive(&s_inLock);
		NoteDrop();
		return;
	}
	s_bucket.tokens -= 1.0;
	if (s_count >= kQueue)
	{
		ReleaseSRWLockExclusive(&s_inLock);
		NoteDrop();
		return;
	}
	const int i = (s_head + s_count) % kQueue;
	CafeNetFrame* f = &s_q[i];
	f->idHash = idHash;
	f->prefix = prefix;
	f->len = (uint16_t)len;
	if (len)
		memcpy(f->data, data, len);
	s_count++;
	ReleaseSRWLockExclusive(&s_inLock);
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
		AcquireSRWLockExclusive(&s_inLock);
		if (s_count <= 0)
		{
			ReleaseSRWLockExclusive(&s_inLock);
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
			ReleaseSRWLockExclusive(&s_inLock);
			if (blocked >= queued)
				break;
			continue;
		}
		s_head = (s_head + 1) % kQueue;
		s_count--;
		ReleaseSRWLockExclusive(&s_inLock);
		blocked = 0;
		if (!p)
		{
			NoteDrop();
			continue;
		}
		s_pRead = local.data;
		s_nRead = local.len;
		PluginHost_Call(p, CAFE_CB_NET, -1, 0);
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
	(void)slot;
	if (len > CAFE_NET_MAX)
		return CAFE_BADARG;
	if (len && !data)
		return CAFE_BADARG;
	CafePluginRec* p = PluginHost_Current();
	if (!p)
		return CAFE_DENIED;

	uint8_t frame[14 + CAFE_NET_MAX];
	PutU32(frame + 0, kMagic);
	PutU32(frame + 4, PluginHost_Fnv1a32(p->id));
	PutU32(frame + 8, PluginHost_ArtifactPrefix(p->sha));
	PutU16(frame + 12, len);
	if (len)
		memcpy(frame + 14, data, len);
	const uint16_t n = (uint16_t)(14u + len);

	AcquireSRWLockExclusive(&s_outLock);
	if (s_outCount >= kOutQueue)
	{
		ReleaseSRWLockExclusive(&s_outLock);
		return CAFE_FULL;
	}
	const int i = (s_outHead + s_outCount) % kOutQueue;
	s_out[i].len = n;
	memcpy(s_out[i].data, frame, n);
	s_outCount++;
	ReleaseSRWLockExclusive(&s_outLock);
	return CAFE_OK;
}

void PluginNet_WriteOutgoing(bf_write* send)
{
	if (!send)
		return;
	for (int n = 0; n < kOutQueue; ++n)
	{
		uint16_t len = 0;
		uint8_t frame[14 + CAFE_NET_MAX];
		AcquireSRWLockExclusive(&s_outLock);
		if (s_outCount <= 0)
		{
			ReleaseSRWLockExclusive(&s_outLock);
			return;
		}
		const CafeNetOut* f = &s_out[s_outHead];
		const int need = 24 + (int)f->len * 8;
		if (send->GetNumBitsLeft() < need)
		{
			ReleaseSRWLockExclusive(&s_outLock);
			return;
		}
		len = f->len;
		if (len > sizeof(frame))
			len = (uint16_t)sizeof(frame);
		memcpy(frame, f->data, len);
		s_outHead = (s_outHead + 1) % kOutQueue;
		s_outCount--;
		ReleaseSRWLockExclusive(&s_outLock);

		send->WriteUBitLong(68, NETMSG_TYPE_BITS);
		send->WriteOneBit(0);
		send->WriteShort((int)len);
		if (len)
			send->WriteBytes(frame, (int)len);
		if (send->IsOverflowed())
			return;
	}
}

static void NetReset(void)
{
	AcquireSRWLockExclusive(&s_inLock);
	s_head = 0;
	s_count = 0;
	s_pRead = NULL;
	s_nRead = 0;
	ReleaseSRWLockExclusive(&s_inLock);
	AcquireSRWLockExclusive(&s_outLock);
	s_outHead = 0;
	s_outCount = 0;
	ReleaseSRWLockExclusive(&s_outLock);
}

static struct CafeNetReg
{
	CafeNetReg(void)
	{
		PluginHost_SetNetOps(NetSend, NetRead, NetReset, NULL);
	}
} s_cafeNetReg;
