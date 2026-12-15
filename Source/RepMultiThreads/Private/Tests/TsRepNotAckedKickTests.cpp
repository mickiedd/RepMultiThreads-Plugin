// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "TsRepNotAckedKick.h"

#if WITH_DEV_AUTOMATION_TESTS

// Pure policy tests also run in the isolated standalone host; no editor objects are used.

// Regression tests for the send-direction incompatible-server kick gating
// (TsRepNotAckedKick::Evaluate). The defect these exist for: on 2026-07-29 a healthy DS — answering
// every heartbeat at 17ms RTT — kicked players three times with
// "80 consecutive reliable bunches unacked ... Returning player to login". Cause: the retry tasks for
// every relevant actor are armed together during the post-travel spawn burst, so they all expire in the
// same Task::Tick. 181 give-ups landed inside a 25ms window and a raw event counter sailed past its
// threshold of 80. Nothing about that burst indicated an incompatible server.

namespace
{
	TsRepNotAckedKick::FConfig MakeConfig()
	{
		// Production defaults at the time of writing.
		TsRepNotAckedKick::FConfig Config;
		Config.Threshold = 20;
		Config.StallSeconds = 5.0f;
		Config.MaxDistanceMeters = 500.0f;
		Config.SampleWindowSeconds = 1.0f;
		Config.MinStreakSeconds = 30.0f;
		return Config;
	}

	// A give-up for a nearby actor on a connection that has seen no ack for a long time and is not
	// mid-travel — i.e. every gate except the sample window / streak duration is already open.
	TsRepNotAckedKick::FInput MakeStalledInput(const double NowSeconds)
	{
		TsRepNotAckedKick::FInput Input;
		Input.NowSeconds = NowSeconds;
		Input.LastAckSeconds = 1.0;   // ancient: the stall gate is wide open
		Input.DistanceToSelfCm = 0.0; // the player's own actor
		Input.bClientNotReady = false;
		Input.bKickAlreadySent = false;
		return Input;
	}
}

// The exact production failure: 181 give-ups inside a 25ms Task::Tick must NOT reach the threshold.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNotAckedKickBurstDoesNotKickTest,
	"RepMultiThreads.NotAckedKick.BurstDoesNotKick",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepNotAckedKickBurstDoesNotKickTest::RunTest(const FString& Parameters)
{
	const TsRepNotAckedKick::FConfig Config = MakeConfig();
	TsRepNotAckedKick::FState State;

	int32 KickCount = 0;
	// 181 give-ups spread over 25ms, mirroring the 12:16:28.300-28.325 window in the log.
	for (int32 Index = 0; Index < 181; ++Index)
	{
		const double Now = 100.0 + (0.025 * Index) / 181.0;
		if (TsRepNotAckedKick::Evaluate(Config, MakeStalledInput(Now), State) == TsRepNotAckedKick::EAction::Kick)
		{
			++KickCount;
		}
	}

	TestEqual(TEXT("A single-tick burst must not fire the kick"), KickCount, 0);
	TestEqual(TEXT("The whole burst counts as exactly one sample"), (int32)State.SampleCount, 1);
	return true;
}

// A genuinely unreachable server must still be kicked, once the stall is sustained.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNotAckedKickSustainedStallKicksTest,
	"RepMultiThreads.NotAckedKick.SustainedStallKicks",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepNotAckedKickSustainedStallKicksTest::RunTest(const FString& Parameters)
{
	const TsRepNotAckedKick::FConfig Config = MakeConfig();
	TsRepNotAckedKick::FState State;

	double KickAtSeconds = 0.0;
	// One give-up every 2s, as a client whose bunches never ack would produce across repeated retry
	// windows. 40 iterations = 80s, comfortably past both Threshold(20) and MinStreakSeconds(30).
	for (int32 Index = 0; Index < 40 && KickAtSeconds == 0.0; ++Index)
	{
		const double Now = 100.0 + 2.0 * Index;
		if (TsRepNotAckedKick::Evaluate(Config, MakeStalledInput(Now), State) == TsRepNotAckedKick::EAction::Kick)
		{
			KickAtSeconds = Now;
		}
	}

	TestTrue(TEXT("A sustained stall must eventually kick"), KickAtSeconds > 0.0);
	// Threshold 20 samples at >=1s spacing, plus the 30s duration floor: cannot fire before 100+30.
	TestTrue(TEXT("Kick must not fire before the minimum streak duration"), KickAtSeconds >= 130.0);
	return true;
}

// The gate that specifically covers the post-travel spawn storm: while the client cannot apply obj-data
// (actors still spawning / assets still async-loading) no give-up may count, however many arrive.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNotAckedKickClientNotReadyResetsTest,
	"RepMultiThreads.NotAckedKick.ClientNotReadyResets",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepNotAckedKickClientNotReadyResetsTest::RunTest(const FString& Parameters)
{
	const TsRepNotAckedKick::FConfig Config = MakeConfig();
	TsRepNotAckedKick::FState State;

	// Build up a partial streak on a genuinely stalled connection.
	for (int32 Index = 0; Index < 5; ++Index)
	{
		TsRepNotAckedKick::Evaluate(Config, MakeStalledInput(100.0 + 2.0 * Index), State);
	}
	TestEqual(TEXT("Precondition: streak accumulated"), (int32)State.SampleCount, 5);

	// Now the client travels: obj-data cannot apply, so nothing acks for reasons that are ours, not the
	// server's. Give-ups keep arriving; the streak must be discarded, not advanced.
	TsRepNotAckedKick::FInput TravelInput = MakeStalledInput(120.0);
	TravelInput.bClientNotReady = true;
	const TsRepNotAckedKick::EAction Action = TsRepNotAckedKick::Evaluate(Config, TravelInput, State);

	TestEqual(TEXT("Travel/loading give-ups are attributed to the client"),
		(int32)Action, (int32)TsRepNotAckedKick::EAction::ResetClientNotReady);
	TestEqual(TEXT("Streak is cleared while the client is not ready"), (int32)State.SampleCount, 0);

	// Hundreds more during the storm still cannot accumulate.
	for (int32 Index = 0; Index < 300; ++Index)
	{
		TravelInput.NowSeconds = 121.0 + 0.01 * Index;
		TsRepNotAckedKick::Evaluate(Config, TravelInput, State);
	}
	TestEqual(TEXT("A whole post-travel storm accumulates nothing"), (int32)State.SampleCount, 0);
	return true;
}

// An ack proves the server is hearing us; it must clear the streak outright.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNotAckedKickRecentAckResetsTest,
	"RepMultiThreads.NotAckedKick.RecentAckResets",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepNotAckedKickRecentAckResetsTest::RunTest(const FString& Parameters)
{
	const TsRepNotAckedKick::FConfig Config = MakeConfig();
	TsRepNotAckedKick::FState State;

	for (int32 Index = 0; Index < 10; ++Index)
	{
		TsRepNotAckedKick::Evaluate(Config, MakeStalledInput(100.0 + 2.0 * Index), State);
	}
	TestEqual(TEXT("Precondition: streak accumulated"), (int32)State.SampleCount, 10);

	TsRepNotAckedKick::FInput AckedInput = MakeStalledInput(130.0);
	AckedInput.LastAckSeconds = 129.0; // 1s ago, inside StallSeconds(5)
	const TsRepNotAckedKick::EAction Action = TsRepNotAckedKick::Evaluate(Config, AckedInput, State);

	TestEqual(TEXT("A recent ack is decisive"), (int32)Action, (int32)TsRepNotAckedKick::EAction::ResetRecentAck);
	TestEqual(TEXT("Streak cleared by an ack"), (int32)State.SampleCount, 0);
	return true;
}

// Distant actors the server legitimately stops acking must neither advance nor clear the streak.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNotAckedKickDistanceFilterTest,
	"RepMultiThreads.NotAckedKick.DistanceFilter",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepNotAckedKickDistanceFilterTest::RunTest(const FString& Parameters)
{
	const TsRepNotAckedKick::FConfig Config = MakeConfig();
	TsRepNotAckedKick::FState State;

	for (int32 Index = 0; Index < 3; ++Index)
	{
		TsRepNotAckedKick::Evaluate(Config, MakeStalledInput(100.0 + 2.0 * Index), State);
	}

	TsRepNotAckedKick::FInput FarInput = MakeStalledInput(110.0);
	FarInput.DistanceToSelfCm = 600.0 * 100.0; // 600m, beyond MaxDistanceMeters(500)
	const TsRepNotAckedKick::EAction Action = TsRepNotAckedKick::Evaluate(Config, FarInput, State);

	TestEqual(TEXT("Far actors are ignored by the watchdog"),
		(int32)Action, (int32)TsRepNotAckedKick::EAction::IgnoreDistance);
	TestEqual(TEXT("Far actors leave the streak untouched"), (int32)State.SampleCount, 3);
	return true;
}

// The threshold alone must not be sufficient: 20 samples packed into 20 * 1.01s still falls short of the
// 30s duration floor, so the kick waits. This is the second, independent guard against burst kicks.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNotAckedKickMinStreakGuardTest,
	"RepMultiThreads.NotAckedKick.MinStreakGuard",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepNotAckedKickMinStreakGuardTest::RunTest(const FString& Parameters)
{
	const TsRepNotAckedKick::FConfig Config = MakeConfig();
	TsRepNotAckedKick::FState State;

	int32 KickCount = 0;
	// 25 samples at 1.01s spacing = ~24s of streak. Threshold(20) is met; MinStreakSeconds(30) is not.
	for (int32 Index = 0; Index < 25; ++Index)
	{
		if (TsRepNotAckedKick::Evaluate(Config, MakeStalledInput(100.0 + 1.01 * Index), State)
			== TsRepNotAckedKick::EAction::Kick)
		{
			++KickCount;
		}
	}

	TestTrue(TEXT("Threshold was reached"), State.SampleCount >= 20);
	TestEqual(TEXT("Kick withheld until the duration floor is met"), KickCount, 0);

	// One more sample past the 30s mark and it fires.
	const TsRepNotAckedKick::EAction Action = TsRepNotAckedKick::Evaluate(Config, MakeStalledInput(131.0), State);
	TestEqual(TEXT("Kick fires once both conditions hold"), (int32)Action, (int32)TsRepNotAckedKick::EAction::Kick);
	return true;
}

// Threshold 0 disables the kick entirely (the documented escape hatch / live mitigation).
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNotAckedKickDisabledByThresholdTest,
	"RepMultiThreads.NotAckedKick.DisabledByThreshold",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepNotAckedKickDisabledByThresholdTest::RunTest(const FString& Parameters)
{
	TsRepNotAckedKick::FConfig Config = MakeConfig();
	Config.Threshold = 0;
	TsRepNotAckedKick::FState State;

	int32 KickCount = 0;
	for (int32 Index = 0; Index < 500; ++Index)
	{
		if (TsRepNotAckedKick::Evaluate(Config, MakeStalledInput(100.0 + 2.0 * Index), State)
			== TsRepNotAckedKick::EAction::Kick)
		{
			++KickCount;
		}
	}

	TestEqual(TEXT("Threshold 0 never kicks"), KickCount, 0);
	return true;
}

// The one-shot guard: once a kick has been queued for this session, no further kick is reported.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNotAckedKickOneShotTest,
	"RepMultiThreads.NotAckedKick.OneShot",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepNotAckedKickOneShotTest::RunTest(const FString& Parameters)
{
	const TsRepNotAckedKick::FConfig Config = MakeConfig();
	TsRepNotAckedKick::FState State;

	int32 KickCount = 0;
	for (int32 Index = 0; Index < 60; ++Index)
	{
		TsRepNotAckedKick::FInput Input = MakeStalledInput(100.0 + 2.0 * Index);
		Input.bKickAlreadySent = KickCount > 0;
		if (TsRepNotAckedKick::Evaluate(Config, Input, State) == TsRepNotAckedKick::EAction::Kick)
		{
			++KickCount;
		}
	}

	TestEqual(TEXT("Kick is reported exactly once per session"), KickCount, 1);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
