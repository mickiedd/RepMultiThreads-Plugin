// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "TsRepNetInitialOnlyGate.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
TsRepNetInitialOnlyGate::FInputs MakeCompletedInitialSend()
{
	TsRepNetInitialOnlyGate::FInputs Inputs;
	Inputs.bOptimizationEnabled = true;
	Inputs.bActorNetInitialOnly = true;
	Inputs.bIsTsRepActor = true;
	Inputs.bHasChannel = true;
	Inputs.bChannelHasOpenPacket = true;
	Inputs.bIsRecentlyRelevant = true;
	Inputs.ResendState = TsRepNetInitialOnlyGate::EResendState::None;
	return Inputs;
}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNetInitialOnlyGate_InitialAndResendState,
	"RepMultiThreads.GameNetDriver.NetInitialOnlyGate.InitialAndResendState",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepNetInitialOnlyGate_InitialAndResendState::RunTest(const FString&)
{
	using namespace TsRepNetInitialOnlyGate;
	FInputs Inputs = MakeCompletedInitialSend();
	TestTrue(TEXT("A completed normal initial send may suppress its later periodic call"),
		ShouldSkipReplicateActor(Inputs));

	Inputs.bChannelHasOpenPacket = false;
	TestFalse(TEXT("The first channel send is never skipped"), ShouldSkipReplicateActor(Inputs));
	TestTrue(TEXT("A normal first send has its own capture outcome"),
		Classify(Inputs) == EDecision::RejectInitialSend);

	Inputs = MakeCompletedInitialSend();
	Inputs.ResendState = EResendState::SinceCheckpoint;
	Inputs.bChannelOpenedForCheckpoint = false;
	TestFalse(TEXT("The first checkpoint resend is never skipped"), ShouldSkipReplicateActor(Inputs));
	TestTrue(TEXT("A checkpoint first send has its own capture outcome"),
		Classify(Inputs) == EDecision::RejectCheckpointInitialSend);
	Inputs.bChannelOpenedForCheckpoint = true;
	TestTrue(TEXT("A completed checkpoint initial send may suppress later periodic calls"),
		ShouldSkipReplicateActor(Inputs));

	Inputs.ResendState = EResendState::Other;
	TestFalse(TEXT("Unknown/full resend modes remain on the conservative path"),
		ShouldSkipReplicateActor(Inputs));
	TestTrue(TEXT("Unknown/full resend modes have their own capture outcome"),
		Classify(Inputs) == EDecision::RejectUnsupportedResend);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNetInitialOnlyGate_SafetyBoundaries,
	"RepMultiThreads.GameNetDriver.NetInitialOnlyGate.SafetyBoundaries",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepNetInitialOnlyGate_SafetyBoundaries::RunTest(const FString&)
{
	using namespace TsRepNetInitialOnlyGate;
	FInputs Inputs = MakeCompletedInitialSend();

	Inputs.bOptimizationEnabled = false;
	TestFalse(TEXT("The optimization is default-off unless its CVar explicitly opts in"),
		ShouldSkipReplicateActor(Inputs));

	Inputs = MakeCompletedInitialSend();
	Inputs.bNeedsChannelCleanup = true;
	TestFalse(TEXT("Channel close and unloaded-level cleanup are never skipped"),
		ShouldSkipReplicateActor(Inputs));

	Inputs = MakeCompletedInitialSend();
	Inputs.bConnectionSaturated = true;
	TestFalse(TEXT("Saturation handling and its fairness cursor are never skipped"),
		ShouldSkipReplicateActor(Inputs));

	Inputs = MakeCompletedInitialSend();
	Inputs.bHasDestructionInfo = true;
	TestFalse(TEXT("Destruction entries are never eligible"), ShouldSkipReplicateActor(Inputs));

	Inputs = MakeCompletedInitialSend();
	Inputs.bHasPostInitialComponentWork = true;
	TestFalse(TEXT("A component with post-initial work is never skipped"),
		ShouldSkipReplicateActor(Inputs));

	Inputs = MakeCompletedInitialSend();
	Inputs.bHasQueuedRpcWork = true;
	TestFalse(TEXT("Queued RPC work is never skipped"), ShouldSkipReplicateActor(Inputs));

	Inputs = MakeCompletedInitialSend();
	Inputs.bHasKnownReplicatedSubobjects = true;
	TestFalse(TEXT("Known subobject work is never skipped"),
		ShouldSkipReplicateActor(Inputs));

	Inputs = MakeCompletedInitialSend();
	Inputs.bTearOff = true;
	TestFalse(TEXT("Tear-off work is never skipped"), ShouldSkipReplicateActor(Inputs));

	Inputs = MakeCompletedInitialSend();
	Inputs.bIsTsRepActor = false;
	TestFalse(TEXT("Ordinary native-replication actors never use this gate"),
		ShouldSkipReplicateActor(Inputs));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepNetInitialOnlyGate_ExhaustiveDecisions,
	"RepMultiThreads.GameNetDriver.NetInitialOnlyGate.ExhaustiveDecisions",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepNetInitialOnlyGate_ExhaustiveDecisions::RunTest(const FString&)
{
	using namespace TsRepNetInitialOnlyGate;
	static_assert(static_cast<uint8>(EDecision::Count) == 16,
		"Add a focused case whenever the gate gains a terminal decision");

	auto ExpectDecision = [this](const TCHAR* Description, const FInputs& Inputs,
		EDecision Expected)
	{
		TestTrue(Description, Classify(Inputs) == Expected);
		const FString WrapperDescription = FString::Printf(
			TEXT("%s: the boolean wrapper agrees with the classifier"), Description);
		TestEqual(WrapperDescription, ShouldSkipReplicateActor(Inputs),
			Expected == EDecision::SkipReplicateActor);
	};

	FInputs Inputs = MakeCompletedInitialSend();
	ExpectDecision(TEXT("Eligible completed initial send"), Inputs,
		EDecision::SkipReplicateActor);

	Inputs = MakeCompletedInitialSend();
	Inputs.bOptimizationEnabled = false;
	ExpectDecision(TEXT("Optimization disabled"), Inputs,
		EDecision::RejectOptimizationDisabled);

	Inputs = MakeCompletedInitialSend();
	Inputs.bActorNetInitialOnly = false;
	ExpectDecision(TEXT("Actor is not NetInitialOnly"), Inputs,
		EDecision::RejectActorNotNetInitialOnly);

	Inputs = MakeCompletedInitialSend();
	Inputs.bIsTsRepActor = false;
	ExpectDecision(TEXT("Actor is not a TsRep actor"), Inputs,
		EDecision::RejectNotTsRepActor);

	Inputs = MakeCompletedInitialSend();
	Inputs.bHasChannel = false;
	ExpectDecision(TEXT("Actor has no channel"), Inputs, EDecision::RejectNoChannel);

	Inputs = MakeCompletedInitialSend();
	Inputs.bIsRecentlyRelevant = false;
	ExpectDecision(TEXT("Actor is not recently relevant"), Inputs,
		EDecision::RejectNotRecentlyRelevant);

	Inputs = MakeCompletedInitialSend();
	Inputs.bTearOff = true;
	ExpectDecision(TEXT("Actor is tearing off"), Inputs, EDecision::RejectTearOff);

	Inputs = MakeCompletedInitialSend();
	Inputs.bNeedsChannelCleanup = true;
	ExpectDecision(TEXT("Channel needs cleanup"), Inputs,
		EDecision::RejectChannelCleanup);

	Inputs = MakeCompletedInitialSend();
	Inputs.bHasDestructionInfo = true;
	ExpectDecision(TEXT("Priority entry has destruction work"), Inputs,
		EDecision::RejectDestructionInfo);

	Inputs = MakeCompletedInitialSend();
	Inputs.bChannelHasOpenPacket = false;
	ExpectDecision(TEXT("Normal initial send is incomplete"), Inputs,
		EDecision::RejectInitialSend);

	Inputs = MakeCompletedInitialSend();
	Inputs.ResendState = EResendState::SinceCheckpoint;
	Inputs.bChannelOpenedForCheckpoint = false;
	ExpectDecision(TEXT("Checkpoint initial send is incomplete"), Inputs,
		EDecision::RejectCheckpointInitialSend);

	Inputs = MakeCompletedInitialSend();
	Inputs.ResendState = EResendState::Other;
	ExpectDecision(TEXT("Resend mode is unsupported"), Inputs,
		EDecision::RejectUnsupportedResend);

	Inputs = MakeCompletedInitialSend();
	Inputs.bConnectionSaturated = true;
	ExpectDecision(TEXT("Connection or channel is saturated"), Inputs,
		EDecision::RejectConnectionSaturated);

	Inputs = MakeCompletedInitialSend();
	Inputs.bHasPostInitialComponentWork = true;
	ExpectDecision(TEXT("Component can produce post-initial work"), Inputs,
		EDecision::RejectPostInitialComponent);

	Inputs = MakeCompletedInitialSend();
	Inputs.bHasQueuedRpcWork = true;
	ExpectDecision(TEXT("Channel has queued RPC work"), Inputs,
		EDecision::RejectQueuedRpc);

	Inputs = MakeCompletedInitialSend();
	Inputs.bHasKnownReplicatedSubobjects = true;
	ExpectDecision(TEXT("Channel has known replicated subobjects"), Inputs,
		EDecision::RejectKnownSubobject);

	// Multiple blockers still produce one stable outcome. This makes the per-capture outcome
	// counters mutually exclusive and gives their priority an explicit compatibility test.
	Inputs = MakeCompletedInitialSend();
	Inputs.bHasPostInitialComponentWork = true;
	Inputs.bHasQueuedRpcWork = true;
	Inputs.bHasKnownReplicatedSubobjects = true;
	ExpectDecision(TEXT("Component is the first native-work rejection"), Inputs,
		EDecision::RejectPostInitialComponent);

	Inputs.bOptimizationEnabled = false;
	ExpectDecision(TEXT("Disabled is the first overall rejection"), Inputs,
		EDecision::RejectOptimizationDisabled);

	// Exhaust every boolean combination and resend mode against the conservative predicate that
	// preceded the classifier. Splitting native work into capture outcomes must not broaden skips.
	constexpr uint32 BooleanInputCount = 14;
	const EResendState ResendStates[] =
	{
		EResendState::None,
		EResendState::SinceCheckpoint,
		EResendState::Other
	};
	for (uint32 Mask = 0; Mask < (1u << BooleanInputCount); ++Mask)
	{
		auto IsSet = [Mask](uint32 Bit) { return (Mask & (1u << Bit)) != 0; };
		FInputs ExhaustiveInputs;
		ExhaustiveInputs.bOptimizationEnabled = IsSet(0);
		ExhaustiveInputs.bActorNetInitialOnly = IsSet(1);
		ExhaustiveInputs.bIsTsRepActor = IsSet(2);
		ExhaustiveInputs.bHasChannel = IsSet(3);
		ExhaustiveInputs.bChannelHasOpenPacket = IsSet(4);
		ExhaustiveInputs.bChannelOpenedForCheckpoint = IsSet(5);
		ExhaustiveInputs.bIsRecentlyRelevant = IsSet(6);
		ExhaustiveInputs.bTearOff = IsSet(7);
		ExhaustiveInputs.bNeedsChannelCleanup = IsSet(8);
		ExhaustiveInputs.bConnectionSaturated = IsSet(9);
		ExhaustiveInputs.bHasPostInitialComponentWork = IsSet(10);
		ExhaustiveInputs.bHasQueuedRpcWork = IsSet(11);
		ExhaustiveInputs.bHasKnownReplicatedSubobjects = IsSet(12);
		ExhaustiveInputs.bHasDestructionInfo = IsSet(13);

		for (EResendState ResendState : ResendStates)
		{
			ExhaustiveInputs.ResendState = ResendState;
			const bool bExpectedSkip = ExhaustiveInputs.bOptimizationEnabled
				&& ExhaustiveInputs.bActorNetInitialOnly
				&& ExhaustiveInputs.bIsTsRepActor
				&& ExhaustiveInputs.bHasChannel
				&& ExhaustiveInputs.bIsRecentlyRelevant
				&& !ExhaustiveInputs.bTearOff
				&& !ExhaustiveInputs.bNeedsChannelCleanup
				&& !ExhaustiveInputs.bConnectionSaturated
				&& !ExhaustiveInputs.bHasPostInitialComponentWork
				&& !ExhaustiveInputs.bHasQueuedRpcWork
				&& !ExhaustiveInputs.bHasKnownReplicatedSubobjects
				&& !ExhaustiveInputs.bHasDestructionInfo
				&& !IsNetInitial(ExhaustiveInputs);
			const EDecision Decision = Classify(ExhaustiveInputs);
			if (Decision == EDecision::Count
				|| (Decision == EDecision::SkipReplicateActor) != bExpectedSkip)
			{
				AddError(FString::Printf(
					TEXT("Classifier diverged from the conservative predicate: mask=%u resend=%u decision=%u expectedSkip=%d"),
					Mask, static_cast<uint32>(ResendState), static_cast<uint32>(Decision), bExpectedSkip));
				return false;
			}
		}
	}
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
