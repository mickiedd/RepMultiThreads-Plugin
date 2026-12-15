// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "RmtBenchmarkCounters.h"

#if UE_BUILD_DEVELOPMENT
#include <atomic>

namespace
{
	// Control traffic and router egress can originate on different threads.
	std::atomic<uint64> SecondaryBytesSent{0};
	std::atomic<uint64> SecondaryPacketsSent{0};
}

bool FRmtBenchmarkCounters::bEnabled = false;

void FRmtBenchmarkCounters::RecordDatagram(const int32 BytesSent)
{
	SecondaryBytesSent.fetch_add(static_cast<uint64>(BytesSent), std::memory_order_relaxed);
	SecondaryPacketsSent.fetch_add(1, std::memory_order_relaxed);
}
#endif

uint64 FRmtBenchmarkCounters::GetSecondaryBytesSent()
{
#if UE_BUILD_DEVELOPMENT
	return SecondaryBytesSent.load(std::memory_order_relaxed);
#else
	return 0;
#endif
}

uint64 FRmtBenchmarkCounters::GetSecondaryPacketsSent()
{
#if UE_BUILD_DEVELOPMENT
	return SecondaryPacketsSent.load(std::memory_order_relaxed);
#else
	return 0;
#endif
}
