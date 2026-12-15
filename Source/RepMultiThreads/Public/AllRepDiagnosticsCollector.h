// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// FAllRepDiagnosticsCollector
//
// Merges per-worker diagnostics fragments (produced by the C_PrintAllRepDiagnostics handler on each
// rep thread) into a SINGLE dump file on the game thread.
//
// Flow:
//   1. The Main rep thread (exec dispatch) calls BeginCollect(Expected, DestinationFolder) BEFORE
//      fanning C_PrintAllRepDiagnostics out to every active rep worker.
//   2. Each worker builds its per-thread FString fragment (all five datasets for that thread) and
//      hands it to the game thread via AsyncTask(ENamedThreads::GameThread, ...). All such AsyncTasks
//      run serially on the game thread, so AddFragment does not race.
//   3. AddFragment appends the fragment; when Received == Expected it calls WriteNow(), which
//      concatenates a header banner + all fragments (in arrival order) + the global name/location
//      maps (emitted once, game-thread-callable) and writes Saved/Profiling/Rep/AllRepDiagnostics_<ts>.txt.
//   4. Safety net: if not all fragments arrive within 5s (a worker thread dead/stalled), the next
//      AddFragment (or an explicit ForceWriteIfPending tick) flushes whatever arrived with a warning.
//
// This is a process-wide singleton (NOT a TThreadSingleton): it is shared across the Main worker,
// all rep workers, and the game thread. Only the game thread mutates Fragments/Received/bWritten
// (inside AsyncTask); BeginCollect runs on the Main worker before any AsyncTask can execute, so
// Expected/DestinationFolder/StartTime are stable before the first AddFragment.
struct REPMULTITHREADS_API FAllRepDiagnosticsCollector
{
	static FAllRepDiagnosticsCollector& Get();

	// Called on the Main rep worker thread, before fanning pending data out to workers.
	void BeginCollect(int32 InExpected, const FString& InDestinationFolder);

	// Called on the game thread (inside AsyncTask). Appends a worker's fragment and writes the file
	// when the last expected fragment arrives (or the safety-net timeout elapses).
	void AddFragment(FString InThreadName, FString InFragment);

	// Optional game-thread tick hook: flushes if the safety-net timeout has elapsed without a write.
	void ForceWriteIfPending();

private:
	FAllRepDiagnosticsCollector() = default;

	void WriteNow();

	FCriticalSection CS;
	TArray<TPair<FString, FString>> Fragments; // ThreadName, Fragment
	FString DestinationFolder;
	int32 Expected = 0;
	int32 Received = 0;
	bool bWritten = false;
	bool bCollecting = false;
	double StartTime = 0.0;

	// Safety-net deadline (seconds). If fragments don't all arrive by this point, flush what we have.
	static constexpr double SafetyNetSeconds = 5.0;
};
