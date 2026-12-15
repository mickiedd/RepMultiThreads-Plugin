// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "AllRepDiagnosticsCollector.h"

#include "RepUtils.h"
#include "Misc/DateTime.h"
#include "HAL/PlatformTime.h"

FAllRepDiagnosticsCollector& FAllRepDiagnosticsCollector::Get()
{
	static FAllRepDiagnosticsCollector Instance;
	return Instance;
}

void FAllRepDiagnosticsCollector::BeginCollect(int32 InExpected, const FString& InDestinationFolder)
{
	FScopeLock Lock(&CS);
	Expected = InExpected;
	Received = 0;
	bWritten = false;
	bCollecting = true;
	DestinationFolder = InDestinationFolder;
	Fragments.Reset();
	StartTime = FPlatformTime::Seconds();

	UE_LOG(LogTemp, Log, TEXT("[AllRepDiagnostics] BeginCollect: expecting %d fragment(s) -> %s"),
		InExpected, InDestinationFolder.IsEmpty() ? TEXT("Saved/Profiling/Rep") : *InDestinationFolder);
}

void FAllRepDiagnosticsCollector::AddFragment(FString InThreadName, FString InFragment)
{
	bool bShouldWrite = false;
	{
		FScopeLock Lock(&CS);
		if (bWritten) return; // already flushed (e.g. by the safety net)
		Fragments.Emplace(MoveTemp(InThreadName), MoveTemp(InFragment));
		++Received;
		const double Elapsed = FPlatformTime::Seconds() - StartTime;
		if (Received >= Expected || Elapsed > SafetyNetSeconds)
		{
			bShouldWrite = true;
		}
	}
	if (bShouldWrite)
	{
		WriteNow();
	}
}

void FAllRepDiagnosticsCollector::ForceWriteIfPending()
{
	bool bShouldWrite = false;
	{
		FScopeLock Lock(&CS);
		if (!bCollecting || bWritten) return;
		if (FPlatformTime::Seconds() - StartTime > SafetyNetSeconds)
		{
			bShouldWrite = true;
		}
	}
	if (bShouldWrite)
	{
		WriteNow();
	}
}

void FAllRepDiagnosticsCollector::WriteNow()
{
	// Snapshot under lock so the concatenation below is stable.
	TArray<TPair<FString, FString>> LocalFragments;
	FString LocalDestinationFolder;
	int32 LocalExpected = 0;
	int32 LocalReceived = 0;
	{
		FScopeLock Lock(&CS);
		if (bWritten) return;
		bWritten = true;
		bCollecting = false;
		LocalFragments = MoveTemp(Fragments);
		LocalDestinationFolder = MoveTemp(DestinationFolder);
		LocalExpected = Expected;
		LocalReceived = Received;
	}

	// Thread list for the banner.
	FString ThreadList;
	for (const auto& P : LocalFragments)
	{
		ThreadList += P.Key;
		ThreadList += TEXT(", ");
	}
	if (ThreadList.Len() >= 2)
	{
		ThreadList = ThreadList.LeftChop(2);
	}

	FString Content;
	Content += TEXT("=============================================================================\n");
	Content += FString::Printf(TEXT("All Rep Diagnostics - generated %s - threads: %s\n"),
		*FDateTime::Now().ToString(TEXT("%Y-%m-%d %H:%M:%S")), *ThreadList);
	Content += FString::Printf(TEXT("Fragments: %d / expected %d\n"), LocalReceived, LocalExpected);
	Content += TEXT("=============================================================================\n\n");

	for (const auto& P : LocalFragments)
	{
		Content += P.Value;
	}

	// Global name/location maps - emitted once (game-thread-callable via FTsRep::Cache()).
	Content += FTsRepUtils::BuildUniversalGridGlobalMapsString();

	const FString SavedPath = FTsRepUtils::SaveToFile(TEXT("AllRepDiagnostics"), Content, LocalDestinationFolder);
	UE_LOG(LogTemp, Log, TEXT("[AllRepDiagnostics] Wrote %d/%d fragment(s) to %s"),
		LocalReceived, LocalExpected, *SavedPath);

	if (LocalReceived < LocalExpected)
	{
		UE_LOG(LogTemp, Warning, TEXT("[AllRepDiagnostics] Missing %d fragment(s); flushed partial dump after safety-net timeout (%.1fs)."),
			LocalExpected - LocalReceived, SafetyNetSeconds);
	}
}
