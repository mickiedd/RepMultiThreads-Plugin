// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "Math/RandomStream.h"
#include "Misc/ScopeExit.h"
#include "HAL/IConsoleManager.h"
#include "TsRepClientFlowControl.h"
#include "TsRepThread.h"
#include "Structs/ServerSideStructs.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPacketSeqBoundariesTest,
	"RepMultiThreads.Reliability.PacketSeq.BoundariesAndResendMerge",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepPacketSeqBoundariesTest::RunTest(const FString&)
{
	for (uint16 Id : {uint16(1), uint16(2), uint16(32767), uint16(32768), uint16(65533), uint16(65534)})
	{
		TestTrue(TEXT("boundary ID valid"), TsRepPacketSeq::IsValid(Id));
		TestTrue(TEXT("next ID always valid"), TsRepPacketSeq::IsValid(TsRepPacketSeq::Next(Id)));
		TestEqual(TEXT("next distance"), TsRepPacketSeq::Forward(Id, TsRepPacketSeq::Next(Id)), uint32(1));
		TestEqual(TEXT("same serial"), TsRepPacketSeq::Diff(Id, Id), int32(0));
	}
	TestFalse(TEXT("zero invalid"), TsRepPacketSeq::IsValid(0));
	TestFalse(TEXT("65535 invalid"), TsRepPacketSeq::IsValid(65535));
	TestEqual(TEXT("half range is positive"), TsRepPacketSeq::Diff(1, 32768), int32(32767));
	TestEqual(TEXT("past half range is negative"), TsRepPacketSeq::Diff(1, 32769), int32(-32766));
	TestTrue(TEXT("older incoming resend wins across wrap"), TsRepPacketSeq::IsNewer(65530, 2));
	TestFalse(TEXT("newer incoming resend keeps earlier deferred cursor"), TsRepPacketSeq::IsNewer(2, 65530));
	TestEqual(TEXT("wrap missing range count"), TsRepClientFlowControl::MissingPacketCount(2, 65533), uint32(4));
	TestEqual(TEXT("wrap missing range indexing"), TsRepClientFlowControl::MissingPacketAt(65533, 2), uint16(1));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPacketSeqGapsTest,
	"RepMultiThreads.Reliability.PacketSeq.WrapGapsAndTravelReset",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepPacketSeqGapsTest::RunTest(const FString&)
{
	for (const uint16 Last : {uint16(65534), uint16(65532)})
	{
		FPacketIDManager Manager;
		const auto Gap = Manager.ProcessPacket(2, Last, 100.0);
		TestTrue(TEXT("wrap gap reports missing"), Gap.bShouldSendMissingReport);
		TestEqual(TEXT("wrap reports earliest missing"), Gap.MissingPacketID, TsRepPacketSeq::Next(Last));
		TestFalse(TEXT("wrap gap cannot advance"), Gap.bShouldUpdateCachedID);
		Manager.MarkMissingReportSent(Gap.MissingPacketID, 100.0);
		TestFalse(TEXT("same throttle window has no duplicate report"), Manager.ProcessPacket(3, Last, 100.1).bShouldSendMissingReport);
	}
	FPacketIDManager Manager;
	TestTrue(TEXT("65534 to 1 sequential"), Manager.ProcessPacket(1, 65534, 100.0).bShouldUpdateCachedID);
	TestFalse(TEXT("late duplicate 1 cannot regress 300"), Manager.ProcessPacket(1, 300, 100.1).bShouldUpdateCachedID);
	TestFalse(TEXT("zero cannot advance"), Manager.ProcessPacket(0, 300, 100.2).bShouldUpdateCachedID);
	TestFalse(TEXT("reserved max cannot advance"), Manager.ProcessPacket(65535, 300, 100.3).bShouldUpdateCachedID);
	Manager.RecordSkippedRange(65533, 1, false);
	Manager.BunchDataSizeSum = 100;
	FServerSideClientInfo Server(1, 123);
	FTsRepEndpointKey Endpoint;
	FTsRepEndpointKey::Parse(TEXT("192.0.2.9"), 49152, Endpoint);
	Server.Reset(Endpoint, 1, 5);
	Server.CurrentPacketId = 300;
	Server.Reset(Endpoint, 1, 5);
	TestEqual(TEXT("exact proof retry does not restart server IDs"), Server.CurrentPacketId, uint16(300));
	Server.Reset(Endpoint, 2, 5);
	TestEqual(TEXT("new proven route restarts server IDs"), Server.CurrentPacketId, uint16(0));
	Manager.Reset(); // The production Hello proof completion calls this before accepting new data.
	uint16 Cached = 0;
	for (uint16 Id = 1; Id <= 3; ++Id)
	{
		const auto Result = Manager.ProcessPacket(Id, Cached, 200.0 + Id);
		TestFalse(TEXT("fresh proof stream has no stale NAK"), Result.bShouldSendMissingReport || Result.bDiscontinuityRequestMissing);
		TestTrue(TEXT("fresh proof stream advances"), Result.bShouldUpdateCachedID);
		Cached = Result.NewCachedID;
	}
	TestEqual(TEXT("reset clears skipped requests"), Manager.FirstSkippedRawID, uint16(0));
	TestEqual(TEXT("reset clears byte metric"), Manager.BunchDataSizeSum, uint64(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPacketSeqFullCycleTest,
	"RepMultiThreads.Reliability.PacketSeq.Full70000WithLoss",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepPacketSeqFullCycleTest::RunTest(const FString&)
{
	FPacketIDManager Manager;
	FRandomStream Random(0x5EED);
	uint16 Cached = 0;
	uint16 Packet = 1;
	TArray<uint16> Lost;
	int32 LossCount = 0;
	int32 ReportedCount = 0;
	double Now = 100.0;
	for (int32 Index = 0; Index < 70000; ++Index, Packet = TsRepPacketSeq::Next(Packet), Now += 0.001)
	{
		if (Index > 0 && Index < 69999 && Random.RandRange(0, 99) == 0)
		{
			Lost.Add(Packet);
			++LossCount;
			continue;
		}
		auto Result = Manager.ProcessPacket(Packet, Cached, Now);
		if (!Lost.IsEmpty())
		{
			for (uint16 Missing : Lost)
			{
				if (!TestTrue(TEXT("every lost ID is reported"), Result.bShouldSendMissingReport) ||
					!TestEqual(TEXT("earliest loss reported exactly once"), Result.MissingPacketID, Missing) ||
					!TestFalse(TEXT("cache cannot skip a missing ID before timeout"), Result.bShouldUpdateCachedID)) return false;
				++ReportedCount;
				Manager.MarkMissingReportSent(Missing, Now);
				if (!TestFalse(TEXT("repeat arrival within throttle window is suppressed"), Manager.ProcessPacket(Packet, Cached, Now).bShouldSendMissingReport)) return false;
				Cached = Manager.ProcessPacket(Missing, Cached, Now).NewCachedID;
				Result = Manager.ProcessPacket(Packet, Cached, Now);
			}
			Lost.Empty();
		}
		if (!TestTrue(TEXT("recovered stream advances sequentially"), Result.bShouldUpdateCachedID)) return false;
		Cached = Result.NewCachedID;
	}
	TestTrue(TEXT("seed generates substantial one-percent loss"), LossCount > 500 && LossCount < 900);
	TestEqual(TEXT("all losses reported exactly once before recovery"), ReportedCount, LossCount);
	TestEqual(TEXT("stream crosses full cycle"), Cached, uint16(4466));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPacketSeqAbandonedGapTest,
	"RepMultiThreads.Reliability.PacketSeq.BurstLossRetainsRecovery",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepPacketSeqAbandonedGapTest::RunTest(const FString&)
{
	FPacketIDManager Manager;
	const auto Gap = Manager.ProcessPacket(62, 1, 100.0);
	TestEqual(TEXT("60 packet burst starts recovery at 2"), Gap.MissingPacketID, uint16(2));
	TestEqual(TEXT("abandoned gap increments stat"), Manager.NumReliableGapAbandoned, uint64(1));
	// First resend of 2 is lost. Later packets cannot erase its periodic obligation.
	for (uint16 Id = 3; Id <= 61; ++Id) Manager.ProcessPacket(Id, 62, 101.0);
	TestEqual(TEXT("lost first resend stays eligible at periodic cadence"), Manager.FirstSkippedRawID, uint16(2));
	Manager.ProcessPacket(2, 62, 103.0);
	TestEqual(TEXT("all resent IDs clear the recovery obligation"), Manager.FirstSkippedRawID, uint16(0));
	for (int32 Index = 0; Index < 32; ++Index) Manager.RecordSkippedRange(uint16(100 + Index), uint16(100 + Index), true);
	TestEqual(TEXT("range diagnostics bounded"), Manager.SkippedRanges.Num(), 16);
	TestEqual(TEXT("capacity eviction retains only recorded obligations"), Manager.FirstSkippedDividedID, uint16(116));
	return true;
}
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepSkippedGapBudgetTest,
	"RepMultiThreads.Reliability.PacketSeq.SkippedGapBudgetAndSparseClear",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepSkippedGapBudgetTest::RunTest(const FString&)
{
	extern int32 GLargePacketGapThreshold;
	extern float GSendMissingPacketIdDeltaSeconds;
	FPacketIDManager Manager;
	const double Step = FMath::Max(1.0, double(GSendMissingPacketIdDeltaSeconds) + 0.1);
	Manager.RecordSkippedRange(10, 12, false, 100.0);
	for (int32 Attempt = 0; Attempt < 5; ++Attempt)
	{
		TestEqual(TEXT("bounded resend attempt issued"), Manager.PrepareSkippedRequest(false, 13, 100.0 + Attempt * Step), uint16(10));
		TestEqual(TEXT("same cadence cannot spend another attempt"), Manager.PrepareSkippedRequest(false, 13, 100.0 + Attempt * Step), uint16(0));
	}
	TestEqual(TEXT("sixth attempt drops unanswerable obligation"), Manager.PrepareSkippedRequest(false, 13, 100.0 + 5 * Step), uint16(0));
	TestEqual(TEXT("drop stat increments"), Manager.NumReliableGapDropped, uint64(1));
	TestTrue(TEXT("unrecoverable gap requests resync"), Manager.bObjResyncNeeded);
	Manager.RecordSkippedRange(20, 21, true, 100.0);
	TestEqual(TEXT("age limit expires even without retries"), Manager.PrepareSkippedRequest(true, 22, 130.0), uint16(0));
	TestEqual(TEXT("divided expiration increments drop stat"), Manager.NumReliableGapDropped, uint64(2));
	Manager.Reset();
	TestFalse(TEXT("new session supersedes resync demand"), Manager.bObjResyncNeeded);
	Manager.RecordSkippedRange(65534, 1, false, 200.0);
	TestEqual(TEXT("wrap-aware safe request"), Manager.PrepareSkippedRequest(false, 2, 200.0), uint16(65534));
	Manager.ObserveSkippedPacket(1, false);
	Manager.ObserveSkippedPacket(65534, false);
	TestEqual(TEXT("wrap range fully clears"), Manager.SkippedRanges.Num(), 0);
	Manager.RecordSkippedRange(1, 1, false, 210.0);
	const uint16 Far = uint16(FMath::Min(GLargePacketGapThreshold + 2, 65534));
	TestEqual(TEXT("unsafe distance suppressed before send"), Manager.PrepareSkippedRequest(false, Far, 210.0), uint16(0));
	TestTrue(TEXT("unsafe distance requests object resync"), Manager.bObjResyncNeeded);
	Manager.RecordSkippedRange(1, 1, false, 215.0);
	TestEqual(TEXT("exact server kick threshold is also suppressed"), Manager.PrepareSkippedRequest(false, uint16(GLargePacketGapThreshold), 215.0), uint16(0));
	Manager.RecordSkippedRange(1, 1, false, 220.0);
	TestEqual(TEXT("past half-range must not wrap into harmless zero"), Manager.PrepareSkippedRequest(false, 40000, 220.0), uint16(0));
	Manager.RecordSkippedRange(100, 100, false, 230.0);
	Manager.RecordSkippedRange(30000, 30000, false, 230.0);
	Manager.ObserveSkippedPacket(100, false);
	TestEqual(TEXT("sparse clear moves directly to next recorded range"), Manager.FirstSkippedRawID, uint16(30000));
	Manager.ObserveSkippedPacket(30000, false);
	TestEqual(TEXT("final singleton removes range without full-domain scan"), Manager.SkippedRanges.Num(), 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepObjResyncPolicyTest,
	"RepMultiThreads.Reliability.ObjResync.BudgetsCompletionAndTravel",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepObjResyncPolicyTest::RunTest(const FString&)
{
	IConsoleVariable* Enabled = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.ClientObjResyncRequestEnabled"));
	IConsoleVariable* Interval = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.ClientObjResyncRequestIntervalSeconds"));
	IConsoleVariable* Attempts = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.ClientObjResyncRequestMaxAttempts"));
	const int32 OldEnabled = Enabled->GetInt(), OldAttempts = Attempts->GetInt();
	const float OldInterval = Interval->GetFloat();
	Enabled->Set(1, ECVF_SetByCode); Interval->Set(6.0f, ECVF_SetByCode); Attempts->Set(3, ECVF_SetByCode);
	ON_SCOPE_EXIT { Enabled->Set(OldEnabled, ECVF_SetByCode); Interval->Set(OldInterval, ECVF_SetByCode); Attempts->Set(OldAttempts, ECVF_SetByCode); };
	FPacketIDManager Manager;
	Manager.ObserveObjResyncWorldEpoch(1);
	Manager.RecordSkippedRange(10, 11, false, 100.0);
	Manager.PrepareSkippedRequest(false, 12, 130.0); // age abandonment
	const uint32 Request = Manager.PrepareObjResyncRequest(91, 130.0);
	TestTrue(TEXT("abandonment triggers a request"), Request != 0);
	for (int32 i = 0; i < 100; ++i) TestEqual(TEXT("coalesced within window"), Manager.PrepareObjResyncRequest(91, 134.99), uint32(0));
	TestEqual(TEXT("lost request/ACK retries same incident"), Manager.PrepareObjResyncRequest(91, 136.0), Request);
	TestEqual(TEXT("last bounded retry"), Manager.PrepareObjResyncRequest(91, 142.0), Request);
	TestEqual(TEXT("exhaustion cannot busy loop"), Manager.PrepareObjResyncRequest(91, 1000.0), uint32(0));
	TestTrue(TEXT("exhaustion retains unresolved repair demand"), Manager.bObjResyncNeeded);
	TestFalse(TEXT("stale wire cannot complete"), Manager.ObserveObjResyncAck(90, Request, 3, 3));
	TestFalse(TEXT("stale request cannot complete"), Manager.ObserveObjResyncAck(91, Request + 1, 3, 3));
	TestFalse(TEXT("unknown tier cannot complete"), Manager.ObserveObjResyncAck(91, Request, 16, 16));
	TestFalse(TEXT("one tier is not all tiers"), Manager.ObserveObjResyncAck(91, Request, 3, 1));
	TestFalse(TEXT("duplicate tier is not progress"), Manager.ObserveObjResyncAck(91, Request, 3, 1));
	TestTrue(TEXT("late final ACK still completes exhausted request"), Manager.ObserveObjResyncAck(91, Request, 3, 2, 142.0));
	TestFalse(TEXT("completed handoff clears demand"), Manager.bObjResyncNeeded);
	TestEqual(TEXT("completed handoff clears ranges"), Manager.SkippedRanges.Num(), 0);
	TestFalse(TEXT("duplicate completion ignored"), Manager.ObserveObjResyncAck(91, Request, 3, 3));

	Manager.RecordSkippedRange(20, 21, true, 140.0);
	Manager.PrepareSkippedRequest(true, 22, 170.0);
	const uint32 Second = Manager.PrepareObjResyncRequest(91, 170.0);
	TestTrue(TEXT("new incident has distinct correlation"), Second > Request);
	Manager.RecordSkippedRange(30, 31, false, 170.1);
	TestTrue(TEXT("prior incident acknowledged"), Manager.ObserveObjResyncAck(91, Second, 1, 1, 170.0));
	TestEqual(TEXT("new gap survives older ACK"), Manager.SkippedRanges.Num(), 1);
	TestTrue(TEXT("new obligation requires another handoff"), Manager.bObjResyncNeeded);
	TestEqual(TEXT("success cannot bypass rate window"), Manager.PrepareObjResyncRequest(91, 174.9), uint32(0));
	const uint32 Third = Manager.PrepareObjResyncRequest(91, 182.0);
	TestTrue(TEXT("new incident admitted after window"), Third > Second);
	Manager.ObserveObjResyncWorldEpoch(2);
	TestEqual(TEXT("travel clears ranges"), Manager.SkippedRanges.Num(), 0);
	TestFalse(TEXT("travel supersedes outstanding ACK"), Manager.ObserveObjResyncAck(91, Third, 1, 1));
	TestEqual(TEXT("travel suppresses obsolete wire repair"), Manager.PrepareObjResyncRequest(91, 200.0), uint32(0));
	Manager.Reset(); // proven new Hello: same production reset used for travel stream restart
	TestFalse(TEXT("proof rearms repair"), Manager.bObjResyncSuperseded);
	TestEqual(TEXT("proof clears pending request"), Manager.ObjResyncRequestId, uint32(0));

	// Unsafe raw/divided distances and capacity evictions all use the same request path.
	for (bool bDivided : {false, true})
	{
		Manager.Reset();
		Manager.RecordSkippedRange(1, 2, bDivided, 100.0);
		Manager.PrepareSkippedRequest(bDivided, 40000, 100.0);
		TestTrue(TEXT("unsafe distance triggers repair"), Manager.PrepareObjResyncRequest(bDivided ? 922 : 921, 100.0) != 0);
	}
	Manager.Reset();
	for (int32 i = 0; i < 17; ++i) Manager.RecordSkippedRange(uint16(100 + i), uint16(100 + i), false, 100.0);
	TestTrue(TEXT("capacity eviction triggers repair"), Manager.PrepareObjResyncRequest(92, 100.0) != 0);
	Manager.Reset();
	Manager.bObjResyncNeeded = true;
	Enabled->Set(0, ECVF_SetByCode);
	TestEqual(TEXT("client opt-out sends nothing"), Manager.PrepareObjResyncRequest(93, 100.0), uint32(0));
	TestEqual(TEXT("opt-out spends no attempts"), Manager.ObjResyncAttempts, 0);
	Enabled->Set(1, ECVF_SetByCode);
	TestTrue(TEXT("opt-in permits pending repair"), Manager.PrepareObjResyncRequest(93, 101.0) != 0);
	TestEqual(TEXT("wire replacement supersedes pending repair"), Manager.PrepareObjResyncRequest(94, 110.0), uint32(0));
	TestFalse(TEXT("wire replacement clears old demand"), Manager.bObjResyncNeeded);
	Manager.Reset();
	Manager.ObserveObjResyncWorldEpoch(0); // Zero is the real initial world epoch.
	Manager.bObjResyncNeeded = true;
	const uint32 BeforeProof = Manager.PrepareObjResyncRequest(95, 300.0);
	Manager.RecordSkippedRange(50, 51, false, 300.0);
	Manager.ObserveObjResyncWorldEpoch(1);
	TestEqual(TEXT("first travel from epoch zero clears ranges"), Manager.SkippedRanges.Num(), 0);
	TestFalse(TEXT("first travel supersedes old ACK"), Manager.ObserveObjResyncAck(95, BeforeProof, 1, 1));
	Manager.Reset(); // An exact-wire proof refresh must not alias the old correlation.
	Manager.bObjResyncNeeded = true;
	TestEqual(TEXT("same-wire proof preserves rate limit"), Manager.PrepareObjResyncRequest(95, 301.0), uint32(0));
	const uint32 AfterProof = Manager.PrepareObjResyncRequest(95, 306.0);
	TestTrue(TEXT("same-wire proof keeps request namespace monotonic"), AfterProof > BeforeProof);
	TestFalse(TEXT("same-wire old ACK cannot finish new repair"), Manager.ObserveObjResyncAck(95, BeforeProof, 1, 1));

	return true;
}


IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepObjResyncSessionBudgetTest,
	"RepMultiThreads.Reliability.ObjResync.SessionBudgetBackoffAndBoundary",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepObjResyncSessionBudgetTest::RunTest(const FString&)
{
	const TCHAR* Names[] = {TEXT("tsrep.ClientObjResyncRequestEnabled"), TEXT("tsrep.ClientObjResyncRequestIntervalSeconds"),
		TEXT("tsrep.ServerObjResyncRequestIntervalSeconds"), TEXT("tsrep.ClientObjResyncMaxPerSession"),
		TEXT("tsrep.ClientObjResyncBackoffMaxSeconds"), TEXT("tsrep.ClientObjResyncRequestMaxAttempts")};
	TArray<IConsoleVariable*> Vars; TArray<float> Old;
	for (const TCHAR* Name : Names) { auto* V = IConsoleManager::Get().FindConsoleVariable(Name); Vars.Add(V); Old.Add(V->GetFloat()); }
	ON_SCOPE_EXIT { for (int32 i = 0; i < Vars.Num(); ++i) Vars[i]->Set(Old[i], ECVF_SetByCode); };
	const float Values[] = {1, 6, 5, 10, 60, 3};
	for (int32 i = 0; i < Vars.Num(); ++i) Vars[i]->Set(Values[i], ECVF_SetByCode);
	FPacketIDManager Manager;
	double Now = 100;
	Manager.bObjResyncNeeded = true;
	uint32 Id = Manager.PrepareObjResyncRequest(51, Now, 1001);
	TestTrue(TEXT("first incident admitted"), Id != 0);
	TestEqual(TEXT("retry just before boundary held"), Manager.PrepareObjResyncRequest(51, 105.999), uint32(0));
	TestEqual(TEXT("retry exactly at boundary admitted"), Manager.PrepareObjResyncRequest(51, 106), Id);
	TestEqual(TEXT("retry does not spend another session request"), Manager.ObjResyncSessionRequests, 1);
	Now = 107; // Completion can arrive later than the send.
	TestTrue(TEXT("handoff completes"), Manager.ObserveObjResyncAck(51, Id, 1, 1, Now));
	const double Delays[] = {6, 12, 24, 48, 60, 60, 60, 60, 60};
	for (int32 i = 0; i < 9; ++i)
	{
		Manager.bObjResyncNeeded = true;
		TestEqual(TEXT("backoff held until completion plus delay"), Manager.PrepareObjResyncRequest(51, Now + Delays[i] - 0.001), uint32(0));
		Now += Delays[i];
		const uint32 Next = Manager.PrepareObjResyncRequest(51, Now);
		TestTrue(TEXT("doubling/capped boundary admits next ID"), Next > Id); Id = Next;
		TestTrue(TEXT("completion advances backoff once"), Manager.ObserveObjResyncAck(51, Id, 1, 1, Now));
		TestFalse(TEXT("duplicate completion cannot advance backoff"), Manager.ObserveObjResyncAck(51, Id, 1, 1, Now));
	}
	Manager.bObjResyncNeeded = true;
	for (int32 i = 0; i < 20; ++i) TestEqual(TEXT("eleventh incident denied"), Manager.PrepareObjResyncRequest(51, Now + 1000 + i), uint32(0));
	TestEqual(TEXT("single client warning/stat event per session"), Manager.NumClientObjResyncBudgetExhausted, uint64(1));
	TestEqual(TEXT("only ten IDs spent"), Manager.ObjResyncSessionRequests, 10);
	Manager.ObserveObjResyncWorldEpoch(0); Manager.ObserveObjResyncWorldEpoch(1);
	Manager.Reset(); Manager.bObjResyncNeeded = true;
	TestEqual(TEXT("travel/same-wire proof cannot replenish budget"), Manager.PrepareObjResyncRequest(51, Now + 2000), uint32(0));
	TestEqual(TEXT("same-wire proof retains completion count"), Manager.ObjResyncCompleted, 10);
	TestEqual(TEXT("same-wire proof cannot re-log exhaustion"), Manager.NumClientObjResyncBudgetExhausted, uint64(1));
	Manager.Reset(); Manager.bObjResyncNeeded = true;
	Id = Manager.PrepareObjResyncRequest(52, Now);
	TestTrue(TEXT("proven new wire rearms immediately"), Id != 0);
	TestEqual(TEXT("new wire clears completed backoff"), Manager.ObjResyncCompleted, 0);
	TestEqual(TEXT("new wire starts new budget"), Manager.ObjResyncSessionRequests, 1);
	TestTrue(TEXT("new wire completion"), Manager.ObserveObjResyncAck(52, Id, 1, 1, Now));
	Manager.Reset(); Manager.bObjResyncNeeded = true;
	TestEqual(TEXT("same-wire proof retains actual completion cooldown"), Manager.PrepareObjResyncRequest(52, Now + 5.999), uint32(0));
	TestTrue(TEXT("new session backoff starts at base again"), Manager.PrepareObjResyncRequest(52, Now + 6) > Id);
	// Runtime local configuration clamp, including server intervals above the cap.
	Vars[1]->Set(1.0f, ECVF_SetByCode); Vars[2]->Set(8.0f, ECVF_SetByCode);
	FPacketIDManager Clamped; Clamped.bObjResyncNeeded = true;
	Id = Clamped.PrepareObjResyncRequest(53, 100);
	TestEqual(TEXT("runtime server plus margin clamp rejects early retry"), Clamped.PrepareObjResyncRequest(53, 108.499), uint32(0));
	TestEqual(TEXT("runtime clamp admits exact boundary"), Clamped.PrepareObjResyncRequest(53, 108.5), Id);
	TestEqual(TEXT("client already above server unchanged"), TsRepObjResyncPolicy::ClientIntervalSeconds(12, 8), 12.0);
	TestEqual(TEXT("cap cannot undercut server margin"), TsRepObjResyncPolicy::BackoffSeconds(80.5, 60, 10), 80.5);
	return true;
}

#endif
