// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreTypes.h"

/**
 * Process totals for server-to-client UDP traffic outside UIpConnection::LowLevelSend.
 * Includes this server's final router egress and direct control datagrams. Excludes
 * internal forwarding and IP/UDP headers. Read deltas in a Development server run
 * with -RmtBenchmark and its own router port. Otherwise both counters stay zero.
 */
class FRmtBenchmarkCounters final
{
public:
	static REPMULTITHREADS_API uint64 GetSecondaryBytesSent();
	static REPMULTITHREADS_API uint64 GetSecondaryPacketsSent();

#if UE_BUILD_DEVELOPMENT
private:
	friend class FRepMultiThreadsModule;
	friend class FTsRepRouterRunnable;
	friend class UGameNetConnection;

	// Set once during module startup, before any sockets or worker threads exist.
	static bool bEnabled;
	static void RecordDatagram(int32 BytesSent);
#endif
};
