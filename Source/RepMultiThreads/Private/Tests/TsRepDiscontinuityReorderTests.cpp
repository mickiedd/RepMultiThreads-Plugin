// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Reordered duplicate packets must not turn an already received range into a new NAK.
// These tests use the real packet manager and require no world, socket, or live session.

#include "Misc/AutomationTest.h"
#include "TsRepThread.h"

#if WITH_DEV_AUTOMATION_TESTS

extern float GSendMissingPacketIdDeltaSeconds;
extern int32 GPacketDiscontinuityCheckWindow;
extern int32 GSignificantGapLogThreshold;
extern int32 GOutOfOrderToleranceWindow;
extern int32 GBunchPacketIDListNumLimitation;
extern int32 GReceivedPacketHistory;

namespace
{
struct FScopedDiscontinuityReorderSettings
{
	const float PreviousReportCadence = GSendMissingPacketIdDeltaSeconds;
	const int32 PreviousCheckWindow = GPacketDiscontinuityCheckWindow;
	const int32 PreviousSignificantGap = GSignificantGapLogThreshold;
	const int32 PreviousOutOfOrderTolerance = GOutOfOrderToleranceWindow;
	const int32 PreviousCacheLimit = GBunchPacketIDListNumLimitation;
	const int32 PreviousReceivedHistory = GReceivedPacketHistory;

	FScopedDiscontinuityReorderSettings()
	{
		// Remove the wall-clock throttle from this deterministic detector test.
		GSendMissingPacketIdDeltaSeconds = 0.0f;
		GPacketDiscontinuityCheckWindow = 10;
		GSignificantGapLogThreshold = 5;
		GOutOfOrderToleranceWindow = 3;
		GBunchPacketIDListNumLimitation = 2000;
		GReceivedPacketHistory = 1;
	}

	~FScopedDiscontinuityReorderSettings()
	{
		GSendMissingPacketIdDeltaSeconds = PreviousReportCadence;
		GPacketDiscontinuityCheckWindow = PreviousCheckWindow;
		GSignificantGapLogThreshold = PreviousSignificantGap;
		GOutOfOrderToleranceWindow = PreviousOutOfOrderTolerance;
		GBunchPacketIDListNumLimitation = PreviousCacheLimit;
		GReceivedPacketHistory = PreviousReceivedHistory;
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReorderedDuplicatesDoNotRequestReceivedPackets,
	"RepMultiThreads.Reliability.ReorderedDuplicatesDoNotRequestReceivedPackets",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepReorderedDuplicatesDoNotRequestReceivedPackets::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketIDManager Manager;
	uint16 CachedLastPacketID = 0;
	int32 InitialReportCandidates = 0;

	// Establish that every ID, including 51 through 59, has actually been received.
	for (uint16 PacketID = 1; PacketID <= 100; ++PacketID)
	{
		const FPacketProcessResult Result =
			Manager.ProcessPacket(PacketID, CachedLastPacketID, 100.0 + PacketID);
		InitialReportCandidates += Result.bShouldSendMissingReport || Result.bDiscontinuityRequestMissing;
		if (Result.bShouldUpdateCachedID)
		{
			CachedLastPacketID = Result.NewCachedID;
		}
	}
	TestEqual(TEXT("An entirely in-order stream has no report candidates"), InitialReportCandidates, 0);
	TestEqual(TEXT("The complete stream advances the cache to 100"), CachedLastPacketID, static_cast<uint16>(100));

	// Both duplicates are older than the cache by more than the small-reorder tolerance.
	// Their arrival-order pair 50 -> 60 is not evidence that 51 through 59 are missing.
	const FPacketProcessResult FirstDuplicate = Manager.ProcessPacket(50, CachedLastPacketID, 201.0);
	TestFalse(TEXT("The first duplicate does not move the reliable cache backwards"), FirstDuplicate.bShouldUpdateCachedID);
	TestFalse(TEXT("The first duplicate does not create a primary gap"), FirstDuplicate.bShouldSendMissingReport);
	TestFalse(TEXT("The first duplicate does not create a historical gap"), FirstDuplicate.bDiscontinuityRequestMissing);

	const FPacketProcessResult SecondDuplicate = Manager.ProcessPacket(60, CachedLastPacketID, 202.0);
	TestFalse(TEXT("The second duplicate does not move the reliable cache backwards"), SecondDuplicate.bShouldUpdateCachedID);
	TestFalse(TEXT("The second duplicate does not create a primary gap"), SecondDuplicate.bShouldSendMissingReport);
	TestFalse(TEXT("Reordered duplicates must not request the already received packet 51"),
		SecondDuplicate.bDiscontinuityRequestMissing);
	if (SecondDuplicate.bDiscontinuityRequestMissing)
	{
		AddInfo(FString::Printf(TEXT("Spurious historical MissingID=%u, reliable cache=%u"),
			SecondDuplicate.DiscontinuityMissingPacketID, CachedLastPacketID));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepHistoricalGapClosesAfterLateFill,
	"RepMultiThreads.Reliability.HistoricalGapClosesAfterLateFill",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepHistoricalGapClosesAfterLateFill::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Detector;
	Detector.AddPacket(50);
	Detector.AddPacket(60);
	const FDiscontinuityResult InitialGap = Detector.DetectDiscontinuities(60);
	TestTrue(TEXT("The initially absent range 51 through 59 remains reportable"), InitialGap.bShouldRequestMissing);
	TestEqual(TEXT("The first missing packet is 51"), InitialGap.RequestMissingPacketID, static_cast<uint16>(51));

	// Keep the original 50 -> 60 arrival pair inside the ten-pair scan window.
	for (uint16 PacketID = 51; PacketID <= 59; ++PacketID)
	{
		Detector.AddPacket(PacketID);
	}
	const FDiscontinuityResult FilledGap = Detector.DetectDiscontinuities(60);
	TestFalse(TEXT("Late delivery of the complete missing range closes the historical gap"),
		FilledGap.bShouldRequestMissing);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepHistoricalGapKeepsRemainingMissingPacket,
	"RepMultiThreads.Reliability.HistoricalGapKeepsRemainingMissingPacket",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepHistoricalGapKeepsRemainingMissingPacket::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	// Cover both a middle hole and the last hole in an originally significant gap.
	// Filling its prefix must not make the last hole fall below the significance gate.
	for (const uint16 StillMissing : {static_cast<uint16>(55), static_cast<uint16>(59)})
	{
		FPacketDiscontinuityDetector Detector;
		Detector.AddPacket(50);
		Detector.AddPacket(60);
		for (uint16 PacketID = 51; PacketID <= 59; ++PacketID)
		{
			if (PacketID != StillMissing)
			{
				Detector.AddPacket(PacketID);
			}
		}
		const FDiscontinuityResult RemainingGap = Detector.DetectDiscontinuities(60);
		TestTrue(TEXT("A partially recovered historical gap remains reportable"), RemainingGap.bShouldRequestMissing);
		TestEqual(TEXT("Recovery asks for the actual remaining hole instead of an already received prefix"),
			RemainingGap.RequestMissingPacketID, StillMissing);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepHistoricalDetectorHandlesWrapAndRepeatedIds,
	"RepMultiThreads.Reliability.HistoricalDetectorHandlesWrapAndRepeatedIds",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepHistoricalDetectorHandlesWrapAndRepeatedIds::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Complete;
	for (uint32 PacketID = 65530; PacketID <= 65534; ++PacketID)
	{
		Complete.AddPacket(static_cast<uint16>(PacketID));
	}
	for (uint16 PacketID = 1; PacketID <= 10; ++PacketID)
	{
		Complete.AddPacket(PacketID);
	}
	TestFalse(TEXT("The valid 65534 to 1 transition is not a historical gap"),
		Complete.DetectDiscontinuities(10).bShouldRequestMissing);
	Complete.AddPacket(65532);
	Complete.AddPacket(6);
	TestFalse(TEXT("Late duplicates from either side of wrap do not invent a missing range"),
		Complete.DetectDiscontinuities(6).bShouldRequestMissing);

	FPacketDiscontinuityDetector MissingAfterWrap;
	MissingAfterWrap.AddPacket(65533);
	MissingAfterWrap.AddPacket(65534);
	MissingAfterWrap.AddPacket(1);
	MissingAfterWrap.AddPacket(10);
	const FDiscontinuityResult Gap = MissingAfterWrap.DetectDiscontinuities(10);
	TestTrue(TEXT("A real forward gap after wrap is still reportable"), Gap.bShouldRequestMissing);
	TestEqual(TEXT("Recovery after wrap starts at the valid missing ID 2"), Gap.RequestMissingPacketID, static_cast<uint16>(2));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepHistoricalReceivedEvidenceFollowsCacheLifetime,
	"RepMultiThreads.Reliability.HistoricalReceivedEvidenceFollowsCacheLifetime",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepHistoricalReceivedEvidenceFollowsCacheLifetime::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Cleared;
	Cleared.AddPacket(50);
	Cleared.AddPacket(60);
	TestTrue(TEXT("A request exists before clearing the history"), Cleared.DetectDiscontinuities(60).bShouldRequestMissing);
	Cleared.MarkMissingRequestSent(51);
	Cleared.AddPacket(51);
	Cleared.ClearCache();
	TestEqual(TEXT("ClearCache releases the arrival history"), Cleared.GetCacheSize(), 0);
	Cleared.AddPacket(50);
	Cleared.AddPacket(60);
	const FDiscontinuityResult AfterClear = Cleared.DetectDiscontinuities(60);
	TestTrue(TEXT("A new history does not inherit old received IDs or request suppression"), AfterClear.bShouldRequestMissing);
	TestEqual(TEXT("Packet 51 is missing in the new history"), AfterClear.RequestMissingPacketID, static_cast<uint16>(51));

	FPacketDiscontinuityDetector Trimmed;
	Trimmed.AddPacket(40);
	Trimmed.AddPacket(41);
	Trimmed.AddPacket(50);
	Trimmed.CleanupCache(2); // Only the final 50 remains in the bounded evidence horizon.
	TestEqual(TEXT("CleanupCache retains only its suffix"), Trimmed.GetCacheSize(), 1);
	Trimmed.AddPacket(40);
	Trimmed.AddPacket(50);
	const FDiscontinuityResult AfterTrim = Trimmed.DetectDiscontinuities(50);
	TestTrue(TEXT("Trimmed-away received evidence does not suppress later requests"), AfterTrim.bShouldRequestMissing);
	TestEqual(TEXT("Packet 41 lies outside the retained evidence horizon"), AfterTrim.RequestMissingPacketID, static_cast<uint16>(41));

	GBunchPacketIDListNumLimitation = 8;
	FPacketDiscontinuityDetector Evicted;
	for (uint16 PacketID = 51; PacketID <= 70; ++PacketID)
	{
		Evicted.AddPacket(PacketID);
	}
	TestEqual(TEXT("The arrival history stays bounded by the configured cap"), Evicted.GetCacheSize(), 8);
	Evicted.AddPacket(50);
	Evicted.AddPacket(60);
	const FDiscontinuityResult AfterEviction = Evicted.DetectDiscontinuities(60);
	TestTrue(TEXT("An evicted ID is unknown instead of permanently marked received"), AfterEviction.bShouldRequestMissing);
	TestEqual(TEXT("Evicted packet 51 can be requested in a later observed gap"), AfterEviction.RequestMissingPacketID, static_cast<uint16>(51));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepPacketManagerResetClearsHistoricalReceivedEvidence,
	"RepMultiThreads.Reliability.PacketManagerResetClearsHistoricalReceivedEvidence",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPacketManagerResetClearsHistoricalReceivedEvidence::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketIDManager Manager;
	uint16 CachedLastPacketID = 0;
	for (uint16 PacketID = 1; PacketID <= 100; ++PacketID)
	{
		const FPacketProcessResult Result = Manager.ProcessPacket(PacketID, CachedLastPacketID, 100.0 + PacketID);
		CachedLastPacketID = Result.NewCachedID;
	}
	Manager.MarkDiscontinuityRequestSent(51);
	Manager.Reset();
	const FPacketProcessResult First = Manager.ProcessPacket(50, 0, 300.0);
	const FPacketProcessResult Gap = Manager.ProcessPacket(60, First.NewCachedID, 301.0);
	TestTrue(TEXT("The fresh session can report a real primary gap"), Gap.bShouldSendMissingReport);
	TestEqual(TEXT("The fresh primary gap starts at 51"), Gap.MissingPacketID, static_cast<uint16>(51));
	TestTrue(TEXT("Manager reset clears the old session's historical received evidence"), Gap.bDiscontinuityRequestMissing);
	TestEqual(TEXT("The fresh historical gap also starts at 51"), Gap.DiscontinuityMissingPacketID, static_cast<uint16>(51));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepHistoricalDuplicateEvictionPreservesReceivedEvidence,
	"RepMultiThreads.Reliability.HistoricalDuplicateEvictionPreservesReceivedEvidence",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepHistoricalDuplicateEvictionPreservesReceivedEvidence::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	GBunchPacketIDListNumLimitation = 8;
	FPacketDiscontinuityDetector Detector;
	const uint16 Arrivals[] = {50, 51, 52, 53, 54, 50, 49, 55};
	for (const uint16 PacketID : Arrivals)
	{
		Detector.AddPacket(PacketID);
	}
	// Evict the first occurrence of 50, retaining its later occurrence and all IDs
	// inside the apparent arrival-order gap 49 -> 55.
	Detector.AddPacket(54);
	TestEqual(TEXT("A duplicate does not defeat the cache bound"), Detector.GetCacheSize(), 8);
	TestFalse(TEXT("Evicting an old duplicate retains evidence supplied by its newer occurrence"),
		Detector.DetectDiscontinuities(54).bShouldRequestMissing);

	// A runtime cap reduction must trim the complete excess, including its membership.
	GBunchPacketIDListNumLimitation = 4;
	Detector.AddPacket(56);
	TestEqual(TEXT("Lowering the cache cap drains all excess history on the next distinct arrival"), Detector.GetCacheSize(), 4);
	const FDiscontinuityResult AfterShrink = Detector.DetectDiscontinuities(56);
	TestTrue(TEXT("An ID whose final occurrence was trimmed becomes unknown"), AfterShrink.bShouldRequestMissing);
	TestEqual(TEXT("The trimmed evidence no longer claims packet 50 was received"),
		AfterShrink.RequestMissingPacketID, static_cast<uint16>(50));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepHistoricalDetectorIgnoresPermutedDuplicates,
	"RepMultiThreads.Reliability.HistoricalDetectorIgnoresPermutedDuplicates",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepHistoricalDetectorIgnoresPermutedDuplicates::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Detector;
	for (uint16 PacketID = 1; PacketID <= 128; ++PacketID)
	{
		Detector.AddPacket(PacketID);
	}
	uint32 RandomState = 0x193A75u;
	int32 FalseReports = 0;
	for (int32 Index = 0; Index < 512; ++Index)
	{
		RandomState = RandomState * 1664525u + 1013904223u;
		const uint16 PacketID = static_cast<uint16>(1 + ((RandomState >> 16) % 128));
		Detector.AddPacket(PacketID);
		FalseReports += Detector.DetectDiscontinuities(PacketID).bShouldRequestMissing;
	}
	TestEqual(TEXT("Arbitrary duplicate arrival order cannot create holes in a fully received retained stream"),
		FalseReports, 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepPacketManagerRecordsMinorLateFills,
	"RepMultiThreads.Reliability.PacketManagerRecordsMinorLateFills",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPacketManagerRecordsMinorLateFills::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketIDManager Manager;
	// The primary cache is already beyond this historical gap. Historical evidence
	// still needs every arrival, including 58 and 59 inside the old three-ID skip.
	Manager.ProcessPacket(50, 61, 300.0);
	const FPacketProcessResult InitialGap = Manager.ProcessPacket(60, 61, 301.0);
	TestTrue(TEXT("The historical 51 through 59 gap remains visible behind the primary cache"),
		InitialGap.bDiscontinuityRequestMissing);
	TestEqual(TEXT("The historical gap begins at 51"), InitialGap.DiscontinuityMissingPacketID, static_cast<uint16>(51));
	FPacketProcessResult LastFill;
	for (uint16 PacketID = 51; PacketID <= 59; ++PacketID)
	{
		LastFill = Manager.ProcessPacket(PacketID, 61, 302.0 + PacketID);
	}
	TestFalse(TEXT("The final late fill does not move the primary cache backwards"), LastFill.bShouldUpdateCachedID);
	TestFalse(TEXT("Minor late fills close their historical gap instead of being ignored"), LastFill.bDiscontinuityRequestMissing);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepHistoricalGapStaysEligibleAsStreamAdvances,
	"RepMultiThreads.Reliability.HistoricalGapStaysEligibleAsStreamAdvances",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepHistoricalGapStaysEligibleAsStreamAdvances::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector LaterLargeGap;
	LaterLargeGap.AddPacket(10);
	LaterLargeGap.AddPacket(12);
	LaterLargeGap.AddPacket(100);
	const FDiscontinuityResult LargeGap = LaterLargeGap.DetectDiscontinuities(100);
	TestTrue(TEXT("A small earliest hole does not suppress a later significant gap"), LargeGap.bShouldRequestMissing);
	TestEqual(TEXT("Recovery still starts at the earliest missing ID"), LargeGap.RequestMissingPacketID, static_cast<uint16>(11));

	FPacketDiscontinuityDetector LaterSequential;
	LaterSequential.AddPacket(10);
	for (uint16 PacketID = 12; PacketID <= 16; ++PacketID)
	{
		LaterSequential.AddPacket(PacketID);
	}
	const FDiscontinuityResult Advanced = LaterSequential.DetectDiscontinuities(16);
	TestTrue(TEXT("A small historical hole becomes eligible as later sequential packets advance"), Advanced.bShouldRequestMissing);
	TestEqual(TEXT("Later sequential arrivals do not hide packet 11"), Advanced.RequestMissingPacketID, static_cast<uint16>(11));

	FPacketDiscontinuityDetector BeforeWrap;
	BeforeWrap.AddPacket(65528);
	for (uint32 PacketID = 65530; PacketID <= 65534; ++PacketID)
	{
		BeforeWrap.AddPacket(static_cast<uint16>(PacketID));
	}
	BeforeWrap.AddPacket(1);
	const FDiscontinuityResult AcrossWrap = BeforeWrap.DetectDiscontinuities(1);
	TestTrue(TEXT("Advancement across wrap preserves an already observed pre-wrap hole"), AcrossWrap.bShouldRequestMissing);
	TestEqual(TEXT("The retained pre-wrap hole uses a valid packet ID"), AcrossWrap.RequestMissingPacketID, static_cast<uint16>(65529));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReceivedHistoryCommitsOnlySuccessfulRequests,
	"RepMultiThreads.Reliability.ReceivedHistoryCommitsOnlySuccessfulRequests",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepReceivedHistoryCommitsOnlySuccessfulRequests::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Detector;
	Detector.AddPacket(50);
	Detector.AddPacket(60);
	const FDiscontinuityResult FirstAttempt = Detector.DetectDiscontinuities(60);
	TestTrue(TEXT("A real historical gap is initially eligible"), FirstAttempt.bShouldRequestMissing);
	// No commit models a failed socket send.
	const FDiscontinuityResult FailedSendRetry = Detector.DetectDiscontinuities(60);
	TestTrue(TEXT("A failed send leaves the same historical gap immediately eligible"), FailedSendRetry.bShouldRequestMissing);
	TestEqual(TEXT("A failed send retries the same missing ID"), FailedSendRetry.RequestMissingPacketID, static_cast<uint16>(51));
	Detector.MarkMissingRequestSent(51);
	TestFalse(TEXT("A successful request is not duplicated before new evidence"), Detector.DetectDiscontinuities(60).bShouldRequestMissing);
	Detector.AddPacket(51);
	const FDiscontinuityResult PrefixRecovered = Detector.DetectDiscontinuities(60);
	TestTrue(TEXT("Receiving the requested prefix permits recovery of the next hole"), PrefixRecovered.bShouldRequestMissing);
	TestEqual(TEXT("The next request skips the successfully received prefix"), PrefixRecovered.RequestMissingPacketID, static_cast<uint16>(52));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReceivedHistoryLegacyModePreservesReference,
	"RepMultiThreads.Reliability.ReceivedHistoryLegacyModePreservesReference",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepReceivedHistoryLegacyModePreservesReference::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	GReceivedPacketHistory = 0;
	FPacketIDManager Legacy;
	uint16 CachedLastPacketID = 0;
	for (uint16 PacketID = 1; PacketID <= 100; ++PacketID)
	{
		CachedLastPacketID = Legacy.ProcessPacket(PacketID, CachedLastPacketID, 100.0 + PacketID).NewCachedID;
	}
	Legacy.ProcessPacket(50, CachedLastPacketID, 201.0);
	const FPacketProcessResult Duplicate = Legacy.ProcessPacket(60, CachedLastPacketID, 202.0);
	TestTrue(TEXT("Mode 0 retains the reproduced legacy duplicate-induced request for A/B"), Duplicate.bDiscontinuityRequestMissing);
	TestEqual(TEXT("The legacy reference still requests received packet 51"), Duplicate.DiscontinuityMissingPacketID, static_cast<uint16>(51));

	FPacketIDManager LegacyMinor;
	LegacyMinor.ProcessPacket(50, 61, 300.0);
	TestFalse(TEXT("Mode 0 retains the legacy minor-out-of-order exclusion"),
		LegacyMinor.ProcessPacket(60, 61, 301.0).bDiscontinuityRequestMissing);

	FPacketDiscontinuityDetector LegacySignificance;
	LegacySignificance.AddPacket(10);
	LegacySignificance.AddPacket(12);
	LegacySignificance.AddPacket(100);
	const FDiscontinuityResult LegacyGap = LegacySignificance.DetectDiscontinuities(100);
	TestTrue(TEXT("Mode 0 retains current-packet-based legacy gap significance"), LegacyGap.bShouldRequestMissing);
	TestEqual(TEXT("Legacy significance still starts its range at 11"), LegacyGap.RequestMissingPacketID, static_cast<uint16>(11));

	FPacketDiscontinuityDetector LegacyWrap;
	LegacyWrap.AddPacket(10);
	LegacyWrap.AddPacket(65532);
	TestTrue(TEXT("Mode 0 preserves the legacy forward predicate for a large numeric jump"),
		LegacyWrap.DetectDiscontinuities(65532).bShouldRequestMissing);

	FPacketDiscontinuityDetector LegacySuppression;
	LegacySuppression.AddPacket(50);
	LegacySuppression.AddPacket(60);
	LegacySuppression.MarkMissingRequestSent(51);
	LegacySuppression.AddPacket(51);
	TestFalse(TEXT("Mode 0 retains legacy suppression after the requested ID arrives"),
		LegacySuppression.DetectDiscontinuities(60).bShouldRequestMissing);

	GBunchPacketIDListNumLimitation = 8;
	FPacketDiscontinuityDetector LegacyEviction;
	for (uint16 PacketID = 1; PacketID <= 8; ++PacketID)
	{
		LegacyEviction.AddPacket(PacketID);
	}
	GBunchPacketIDListNumLimitation = 4;
	LegacyEviction.AddPacket(9);
	TestEqual(TEXT("Mode 0 retains the original one-entry-per-add eviction after a cap reduction"), LegacyEviction.GetCacheSize(), 8);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReceivedHistorySeparatesSparseSequenceCycles,
	"RepMultiThreads.Reliability.ReceivedHistorySeparatesSparseSequenceCycles",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepReceivedHistorySeparatesSparseSequenceCycles::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketIDManager Manager;
	uint16 CachedLastPacketID = 0;
	double NowSeconds = 100.0;
	auto Receive = [&](uint16 PacketID)
	{
		const FPacketProcessResult Result = Manager.ProcessPacket(PacketID, CachedLastPacketID, NowSeconds++);
		if (Result.bShouldUpdateCachedID)
		{
			CachedLastPacketID = Result.NewCachedID;
		}
		return Result;
	};

	Receive(10000);
	// Sparse late arrivals leave an earlier-cycle receipt for 50 in the bounded
	// history. The three later large-gap cleanups remove the preceding anchors,
	// while retaining 50. Every forward advance stays below the serial half range.
	for (const uint16 PacketID : {10, 20, 30, 40, 50, 20000, 40000, 60000})
	{
		Receive(PacketID);
	}
	TestEqual(TEXT("Sparse forward progress reaches the pre-wrap high-water mark"),
		CachedLastPacketID, static_cast<uint16>(60000));
	for (uint16 PacketID = 1; PacketID <= 49; ++PacketID)
	{
		Receive(PacketID);
	}
	TestEqual(TEXT("The new cycle advances to 49"), CachedLastPacketID, static_cast<uint16>(49));

	// Older gaps are outside the normal ten-pair scan window. The recent 49 -> 60
	// pair has never received current-cycle 50, despite the old numeric receipt.
	const FPacketProcessResult CurrentCycleGap = Receive(60);
	TestTrue(TEXT("The primary detector still reports the real current-cycle gap"), CurrentCycleGap.bShouldSendMissingReport);
	TestEqual(TEXT("Primary recovery begins at current-cycle 50"), CurrentCycleGap.MissingPacketID, static_cast<uint16>(50));
	TestTrue(TEXT("Historical recovery must preserve the current-cycle missing range"), CurrentCycleGap.bDiscontinuityRequestMissing);
	TestEqual(TEXT("An earlier-cycle receipt must not skip current-cycle missing packet 50"),
		CurrentCycleGap.DiscontinuityMissingPacketID, static_cast<uint16>(50));
	AddInfo(FString::Printf(TEXT("Sparse-wrap result: PrimaryMissingID=%u HistoricalMissingID=%u HistoricalRequest=%s"),
		CurrentCycleGap.MissingPacketID, CurrentCycleGap.DiscontinuityMissingPacketID,
		CurrentCycleGap.bDiscontinuityRequestMissing ? TEXT("true") : TEXT("false")));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReceivedHistoryPreservesGapsAndLateFillsAcrossWrap,
	"RepMultiThreads.Reliability.ReceivedHistoryPreservesGapsAndLateFillsAcrossWrap",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepReceivedHistoryPreservesGapsAndLateFillsAcrossWrap::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Detector;
	Detector.AddPacket(65528);
	Detector.AddPacket(65534);
	Detector.AddPacket(2);
	const FDiscontinuityResult Initial = Detector.DetectDiscontinuities(2);
	TestTrue(TEXT("An observed numeric pre-wrap gap remains recoverable after wrap"), Initial.bShouldRequestMissing);
	TestEqual(TEXT("The pre-wrap gap requests its first missing ID"), Initial.RequestMissingPacketID, static_cast<uint16>(65529));
	for (uint32 PacketID = 65529; PacketID <= 65532; ++PacketID)
	{
		Detector.AddPacket(static_cast<uint16>(PacketID));
	}
	const FDiscontinuityResult Remaining = Detector.DetectDiscontinuities(2);
	TestTrue(TEXT("Late pre-wrap fills preserve the final retained hole's significance"), Remaining.bShouldRequestMissing);
	TestEqual(TEXT("The remaining pre-wrap hole keeps its own cycle"), Remaining.RequestMissingPacketID, static_cast<uint16>(65533));
	Detector.AddPacket(65533);
	TestFalse(TEXT("Filling the pre-wrap numeric gap closes historical recovery"), Detector.DetectDiscontinuities(2).bFoundDiscontinuity);
	// The still-unreceived wire 1 belongs to a directly observed backward pair;
	// the primary detector retains responsibility for that separate wrap gap.

	FPacketDiscontinuityDetector SignedSequences;
	for (const uint16 PacketID : {1, 65532, 65534, 5})
	{
		SignedSequences.AddPacket(PacketID);
	}
	const FDiscontinuityResult SignedGap = SignedSequences.DetectDiscontinuities(5);
	TestTrue(TEXT("Late pre-wrap receipts can bound a gap using zero and negative extended keys"), SignedGap.bShouldRequestMissing);
	TestEqual(TEXT("The negative-key missing packet retains its valid pre-wrap wire ID"), SignedGap.RequestMissingPacketID, static_cast<uint16>(65533));
	SignedSequences.AddPacket(65533);
	TestFalse(TEXT("A negative-key receipt closes the retained gap ending at zero-key wire 65534"),
		SignedSequences.DetectDiscontinuities(5).bFoundDiscontinuity);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReceivedHistoryScopesSuccessfulRequestsToSequenceCycle,
	"RepMultiThreads.Reliability.ReceivedHistoryScopesSuccessfulRequestsToSequenceCycle",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepReceivedHistoryScopesSuccessfulRequestsToSequenceCycle::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Detector;
	Detector.AddPacket(50);
	Detector.AddPacket(60);
	TestEqual(TEXT("The first cycle requests 51"), Detector.DetectDiscontinuities(60).RequestMissingPacketID, static_cast<uint16>(51));
	Detector.MarkMissingRequestSent(51);
	TestFalse(TEXT("A committed request suppresses a repeated check in its cycle"), Detector.DetectDiscontinuities(60).bShouldRequestMissing);
	for (const uint16 PacketID : {20000, 40000, 60000})
	{
		Detector.AddPacket(PacketID);
	}
	for (uint16 PacketID = 1; PacketID <= 50; ++PacketID)
	{
		Detector.AddPacket(PacketID);
	}
	Detector.AddPacket(60);
	const FDiscontinuityResult NextCycle = Detector.DetectDiscontinuities(60);
	TestTrue(TEXT("An unfilled old-cycle request cannot suppress a new-cycle gap with the same wire ID"), NextCycle.bShouldRequestMissing);
	TestEqual(TEXT("The new cycle independently requests its missing 51"), NextCycle.RequestMissingPacketID, static_cast<uint16>(51));
	TestTrue(TEXT("A failed new-cycle send remains eligible"), Detector.DetectDiscontinuities(60).bShouldRequestMissing);
	Detector.MarkMissingRequestSent(51);
	TestFalse(TEXT("A successful new-cycle send commits only its selected key"), Detector.DetectDiscontinuities(60).bShouldRequestMissing);
	Detector.ClearCache();
	Detector.AddPacket(50);
	Detector.AddPacket(60);
	TestTrue(TEXT("ClearCache drops both generation and committed-request state"), Detector.DetectDiscontinuities(60).bShouldRequestMissing);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReceivedHistoryKeepsPendingSequenceThroughCleanup,
	"RepMultiThreads.Reliability.ReceivedHistoryKeepsPendingSequenceThroughCleanup",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepReceivedHistoryKeepsPendingSequenceThroughCleanup::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Detector;
	Detector.AddPacket(65528);
	Detector.AddPacket(65534);
	Detector.AddPacket(2);
	const FDiscontinuityResult Selected = Detector.DetectDiscontinuities(2);
	TestEqual(TEXT("Select a genuine pre-wrap candidate"), Selected.RequestMissingPacketID, static_cast<uint16>(65529));
	// This is the manager's order: detect, remove prefix, then commit a successful send.
	Detector.CleanupCache(Selected.FirstDiscontinuityIndex);
	Detector.MarkMissingRequestSent(Selected.RequestMissingPacketID);
	Detector.AddPacket(65528);
	Detector.AddPacket(65534);
	Detector.AddPacket(2);
	TestFalse(TEXT("Prefix cleanup does not discard the pending selected request key"), Detector.DetectDiscontinuities(2).bShouldRequestMissing);
	Detector.AddPacket(65529);
	const FDiscontinuityResult LateFill = Detector.DetectDiscontinuities(2);
	TestTrue(TEXT("A late pre-wrap receipt completes the correct request cycle"), LateFill.bShouldRequestMissing);
	TestEqual(TEXT("The next pre-wrap hole remains eligible"), LateFill.RequestMissingPacketID, static_cast<uint16>(65530));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReceivedHistoryExcludesAmbiguousOldCandidates,
	"RepMultiThreads.Reliability.ReceivedHistoryExcludesAmbiguousOldCandidates",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepReceivedHistoryExcludesAmbiguousOldCandidates::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Detector;
	for (const uint16 PacketID : {10, 100, 20000, 40000, 60000, 1, 50, 60})
	{
		Detector.AddPacket(PacketID);
	}
	const FDiscontinuityResult Gap = Detector.DetectDiscontinuities(60);
	TestTrue(TEXT("A sparse history still contains reportable recent holes"), Gap.bShouldRequestMissing);
	TestEqual(TEXT("Skip old holes beyond half a cycle but preserve the earliest unambiguous retained hole"),
		Gap.RequestMissingPacketID, static_cast<uint16>(40001));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReceivedHistoryRecoversAfterAmbiguousHalfCycle,
	"RepMultiThreads.Reliability.ReceivedHistoryRecoversAfterAmbiguousHalfCycle",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepReceivedHistoryRecoversAfterAmbiguousHalfCycle::RunTest(const FString&)
{
	FScopedDiscontinuityReorderSettings TestSettings;
	FPacketDiscontinuityDetector Detector;
	Detector.AddPacket(50);
	Detector.AddPacket(32817); // Exactly 32767: serial direction cannot be inferred.
	TestFalse(TEXT("The exact half-cycle boundary cannot imply a historical missing range"), Detector.DetectDiscontinuities(32817).bFoundDiscontinuity);
	Detector.AddPacket(40000);
	Detector.AddPacket(60000);
	for (uint16 PacketID = 1; PacketID <= 49; ++PacketID)
	{
		Detector.AddPacket(PacketID);
	}
	Detector.AddPacket(60);
	const FDiscontinuityResult Resumed = Detector.DetectDiscontinuities(60);
	TestTrue(TEXT("Unambiguous progress resumes after the half-cycle reanchor"), Resumed.bShouldRequestMissing);
	TestEqual(TEXT("Evidence preceding an ambiguous reanchor cannot fill a later hole"), Resumed.RequestMissingPacketID, static_cast<uint16>(50));

	FPacketDiscontinuityDetector InvalidEndpoints;
	for (const uint16 PacketID : {50, 0, 65535, 60})
	{
		InvalidEndpoints.AddPacket(PacketID);
	}
	TestFalse(TEXT("Invalid wire endpoints do not create received evidence or gap boundaries"), InvalidEndpoints.DetectDiscontinuities(60).bFoundDiscontinuity);
	InvalidEndpoints.AddPacket(50);
	InvalidEndpoints.AddPacket(60);
	TestEqual(TEXT("A subsequent valid pair can recover independently of invalid endpoints"),
		InvalidEndpoints.DetectDiscontinuities(60).RequestMissingPacketID, static_cast<uint16>(51));
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
