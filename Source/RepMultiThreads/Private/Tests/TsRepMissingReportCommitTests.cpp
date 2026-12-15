// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Regression coverage for the client missing-packet detectors. Detecting a gap only creates a
// send candidate; socket failure happens later, so throttling state must not be committed until
// the caller confirms a successful ClientSendMessage.

#include "Misc/AutomationTest.h"
#include "TsRepThread.h"

#if WITH_DEV_AUTOMATION_TESTS

extern float GMissingPacketDeadlockTimeoutSeconds;
extern float GSendMissingPacketIdDeltaSeconds;
extern int32 GLargePacketGapThreshold;
namespace TsRepClientFlowControl
{
	FRecoveryCursor CaptureReportedRawGap(uint16 ServerCurrentPacketID, uint16 MissingPacketID);
}

namespace
{
struct FScopedReliabilityTestSettings
{
	const float PreviousDeadlockTimeout = GMissingPacketDeadlockTimeoutSeconds;
	const float PreviousReportCadence = GSendMissingPacketIdDeltaSeconds;
	const int32 PreviousLargeGapThreshold = GLargePacketGapThreshold;

	FScopedReliabilityTestSettings()
	{
		GMissingPacketDeadlockTimeoutSeconds = 15.0f;
		GSendMissingPacketIdDeltaSeconds = 2.0f;
		GLargePacketGapThreshold = 50;
	}

	~FScopedReliabilityTestSettings()
	{
		GMissingPacketDeadlockTimeoutSeconds = PreviousDeadlockTimeout;
		GSendMissingPacketIdDeltaSeconds = PreviousReportCadence;
		GLargePacketGapThreshold = PreviousLargeGapThreshold;
	}
};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepMissingReportCommit_PrimaryDetector,
	"RepMultiThreads.Reliability.MissingReportCommitsOnlyAfterSend",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepMissingReportCommit_PrimaryDetector::RunTest(const FString&)
{
	FScopedReliabilityTestSettings TestSettings;
	FMissingPacketDetector Detector;

	const FMissingPacketResult InitialCandidate = Detector.CheckForMissingPackets(48, 21);
	TestTrue(TEXT("Initial gap proposes a missing report"), InitialCandidate.bShouldSendReport);
	TestEqual(TEXT("Initial proposal identifies the first missing packet"),
		InitialCandidate.MissingPacketID, static_cast<uint16>(22));
	TestFalse(TEXT("A report candidate is not recorded as sent"),
		Detector.ShouldRetryMissingReport());

	// Not calling MarkMissingReportSent models a failed socket send. The same unresolved gap must
	// remain immediately eligible.
	const FMissingPacketResult SendFailed = Detector.CheckForMissingPackets(49, 21);
	TestTrue(TEXT("Failed send remains eligible"), SendFailed.bShouldSendReport);
	TestEqual(TEXT("Retry proposes the same first missing packet"),
		SendFailed.MissingPacketID, static_cast<uint16>(22));
	TestFalse(TEXT("Failed send still does not create retry state"),
		Detector.ShouldRetryMissingReport());

	Detector.MarkMissingReportSent(SendFailed.MissingPacketID);
	TestTrue(TEXT("Successful send creates pending retry state"),
		Detector.ShouldRetryMissingReport());

	const FMissingPacketResult AlreadySent = Detector.CheckForMissingPackets(50, 21);
	TestFalse(TEXT("Successfully reported gap is not immediately duplicated"),
		AlreadySent.bShouldSendReport);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepMissingReportCommit_RetryKeepsOriginalRecoveryClock,
	"RepMultiThreads.Reliability.MissingReportRetryKeepsOriginalRecoveryClock",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepMissingReportCommit_RetryKeepsOriginalRecoveryClock::RunTest(const FString&)
{
	FScopedReliabilityTestSettings TestSettings;
	FMissingPacketDetector Detector;

	const FMissingPacketResult InitialGap = Detector.CheckForMissingPackets(27, 7, 100.0);
	TestTrue(TEXT("Initial gap proposes packet 8"), InitialGap.bShouldSendReport);
	TestEqual(TEXT("Initial missing packet is 8"), InitialGap.MissingPacketID, static_cast<uint16>(8));
	Detector.MarkMissingReportSent(InitialGap.MissingPacketID, 100.0);

	const FMissingPacketResult BeforeTimeout = Detector.CheckForMissingPackets(28, 7, 114.0);
	TestFalse(TEXT("Recovery does not give up before the 15 second default timeout"),
		BeforeTimeout.bShouldUpdateCache);

	// Model a successful periodic retry. This must refresh resend cadence without moving the
	// recovery deadline, or a retry cadence shorter than the deadline can block forever.
	Detector.MarkMissingReportSent(InitialGap.MissingPacketID, 114.0);
	TestEqual(TEXT("Retry preserves recovery age"), Detector.GetRecoveryAgeSeconds(114.0), 14.0);

	// AddExpectedErrorPlain, not AddExpectedError: the latter defaults to IsRegex=true, and this
	// pattern is not a valid regex for the text it is meant to match - "[Reliability]" reads as a
	// character class and "***" as repeated quantifiers. It never matched, so the deadlock log below
	// counted as an unexpected error AND the expected-pattern-not-seen check failed, both of them
	// failing a test whose assertions all pass.
	AddExpectedErrorPlain(TEXT("[Reliability][MissingDetector] *** DEADLOCK PREVENTION TRIGGERED ***"),
		EAutomationExpectedErrorFlags::Contains, 1);
	const FMissingPacketResult AfterTimeout = Detector.CheckForMissingPackets(29, 7, 116.0);
	TestTrue(TEXT("Original recovery deadline forces a cache advance despite the recent retry"),
		AfterTimeout.bShouldUpdateCache);
	TestEqual(TEXT("Deadlock prevention is recorded exactly once"),
		AfterTimeout.DeadlockPreventionEvents, static_cast<uint32>(1));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepMissingReportCommit_UnsentCandidateHasNoRecoveryDeadline,
	"RepMultiThreads.Reliability.UnsentMissingCandidateHasNoRecoveryDeadline",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepMissingReportCommit_UnsentCandidateHasNoRecoveryDeadline::RunTest(const FString&)
{
	FScopedReliabilityTestSettings TestSettings;
	FMissingPacketDetector Detector;

	// The synthetic time is intentionally inside the normal two-second resend cadence: a new gap
	// is reactive and must not inherit a cooldown from a previous missing ID.
	const FMissingPacketResult FirstCandidate = Detector.CheckForMissingPackets(48, 21, 1.0);
	TestTrue(TEXT("Unsent gap creates a report candidate"), FirstCandidate.bShouldSendReport);
	TestEqual(TEXT("No successful send means no active recovery clock"),
		Detector.GetRecoveryAgeSeconds(200.0), -1.0);

	const FMissingPacketResult MuchLaterCandidate = Detector.CheckForMissingPackets(49, 21, 200.0);
	TestTrue(TEXT("A failed send remains eligible even much later"),
		MuchLaterCandidate.bShouldSendReport);
	TestFalse(TEXT("An unsent candidate cannot trigger deadlock prevention"),
		MuchLaterCandidate.bShouldUpdateCache);
	TestEqual(TEXT("No deadlock event is emitted before any successful report"),
		MuchLaterCandidate.DeadlockPreventionEvents, static_cast<uint32>(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepMissingReportCommit_SequenceRestoreRearmsRecoveryClock,
	"RepMultiThreads.Reliability.SequenceRestoreRearmsRecoveryClock",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepMissingReportCommit_SequenceRestoreRearmsRecoveryClock::RunTest(const FString&)
{
	FScopedReliabilityTestSettings TestSettings;
	FMissingPacketDetector Detector;

	const FMissingPacketResult FirstGap = Detector.CheckForMissingPackets(10, 7, 100.0);
	Detector.MarkMissingReportSent(FirstGap.MissingPacketID, 100.0);
	const FMissingPacketResult Restored = Detector.CheckForMissingPackets(8, 7, 105.0);
	TestTrue(TEXT("Receiving the expected packet restores the sequence"), Restored.bShouldUpdateCache);
	TestEqual(TEXT("Sequence restoration clears the old recovery clock"),
		Detector.GetRecoveryAgeSeconds(120.0), -1.0);

	const FMissingPacketResult SecondGap = Detector.CheckForMissingPackets(12, 8, 120.0);
	TestTrue(TEXT("A later independent gap proposes a new report"), SecondGap.bShouldSendReport);
	Detector.MarkMissingReportSent(SecondGap.MissingPacketID, 120.0);
	const FMissingPacketResult NewRecovery = Detector.CheckForMissingPackets(13, 8, 121.0);
	TestFalse(TEXT("The new gap receives its own full recovery window"),
		NewRecovery.bShouldUpdateCache);
	TestEqual(TEXT("The new recovery clock starts at its first successful report"),
		Detector.GetRecoveryAgeSeconds(121.0), 1.0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepMissingReportCommit_DiscontinuityDetector,
	"RepMultiThreads.Reliability.DiscontinuityRequestCommitsOnlyAfterSend",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepMissingReportCommit_DiscontinuityDetector::RunTest(const FString&)
{
	FPacketDiscontinuityDetector Detector;
	Detector.AddPacket(10);
	Detector.AddPacket(100);

	const FDiscontinuityResult StartupSuppressed = Detector.DetectDiscontinuities(100);
	TestTrue(TEXT("Historical gap proposes a request"), StartupSuppressed.bShouldRequestMissing);
	TestEqual(TEXT("Historical proposal identifies the first missing packet"),
		StartupSuppressed.RequestMissingPacketID, static_cast<uint16>(11));

	const FDiscontinuityResult SendFailed = Detector.DetectDiscontinuities(100);
	TestTrue(TEXT("Suppressed or failed historical request remains eligible"),
		SendFailed.bShouldRequestMissing);

	Detector.MarkMissingRequestSent(SendFailed.RequestMissingPacketID);
	const FDiscontinuityResult AlreadySent = Detector.DetectDiscontinuities(100);
	TestFalse(TEXT("Successfully sent historical request is not immediately duplicated"),
		AlreadySent.bShouldRequestMissing);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRawResend_FrozenReport,
	"RepMultiThreads.Reliability.DeferredRawResendKeepsReportedRange",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRawResend_FrozenReport::RunTest(const FString&)
{
	using namespace TsRepClientFlowControl;
	// During a 20-client run, 330 new packets appeared between this report and
	// the first recovery pass. The live head would have tripped the 200-ID guard.
	auto Cursor = CaptureReportedRawGap(1515, 1441);
	TestEqual(TEXT("Live head would give an unrelated gap"), MissingPacketCount(1845, 1441), 405u);
	TestTrue(TEXT("The accepted report already has a bounded range"), Cursor.Started);
	TestEqual(TEXT("Admission captures the original gap"), Cursor.Total, 75u);
	TestFalse(TEXT("This range is below the severe-gap threshold"), ShouldKickForRawGap(true, Cursor.Total, 200));
	uint32 Attempted = 0;
	for (uint32 Budget : {32u, 32u, 11u})
	{
		// Starting a later pass cannot extend the range or restart the prefix.
		Cursor.Begin(1845, 1441);
		const uint32 Prefix = FMath::Min(32u, Cursor.Remaining);
		TestEqual(TEXT("Capped recovery prefix"), Prefix, Budget);
		for (uint32 Index = 0; Index < Prefix; ++Index)
		{
			TestEqual(TEXT("Attempt each ID once"), Cursor.Next, uint16(1441 + Attempted));
			Cursor.Advance();
			++Attempted;
		}
	}
	TestEqual(TEXT("Only the original gap was attempted"), Attempted, 75u);
	TestEqual(TEXT("No further work remains"), Cursor.Remaining, 0u);
	auto Wrapped = CaptureReportedRawGap(2, 65533);
	Wrapped.Begin(405, 65533);
	TestEqual(TEXT("Report crosses the reserved-ID boundary"), Wrapped.Total, 4u);
	Wrapped.Advance();
	Wrapped.Advance();
	TestEqual(TEXT("Wrap skips both reserved IDs"), Wrapped.Next, uint16(1));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRawResend_FreshReports,
	"RepMultiThreads.Reliability.FreshRawGapReportsRetainKickPolicy",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRawResend_FreshReports::RunTest(const FString&)
{
	using namespace TsRepClientFlowControl;
	FRawGapObservation Observation;
	auto Observe = [&Observation](uint16 End, uint16 Missing, double Now)
	{
		const auto Report = CaptureReportedRawGap(End, Missing);
		return ObserveRawGap(Observation, 42, Missing, Report.Total, Now, 2.0, 3, 200);
	};
	Observe(1485, 1430, 1.0);
	const auto Progress = Observe(1515, 1441, 1.1);
	TestTrue(TEXT("Advancing missing ID resets the streak"), Progress.bRecoveryProgress);
	TestFalse(TEXT("Progress allows recovery"), Progress.bRepeatedNoProgress || Progress.bImmediateKick);
	TestFalse(TEXT("Second stalled report remains recoverable"), Observe(1520, 1441, 1.2).bRepeatedNoProgress);
	TestTrue(TEXT("Third stalled report still triggers the policy"), Observe(1530, 1441, 1.3).bRepeatedNoProgress);
	TestTrue(TEXT("A genuinely severe fresh report triggers immediately"), Observe(1845, 1441, 4.0).bImmediateKick);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
