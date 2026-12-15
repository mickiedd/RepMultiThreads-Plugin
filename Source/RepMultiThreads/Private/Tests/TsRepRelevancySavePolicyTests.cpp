// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "TsRepRelevancySavePolicy.h"

#if WITH_DEV_AUTOMATION_TESTS

using namespace TsRepRelevancySavePolicy;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancySavePolicy_EnsureOwnerDecisions,
	"RepMultiThreads.RelevancySavePolicy.EnsureOwnerDecisions",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancySavePolicy_EnsureOwnerDecisions::RunTest(const FString&)
{
	const FOwnerDecision NewActor = EvaluateOwner(EMode::EnsureActive, false, true, 7, 7);
	TestTrue(TEXT("A newly active actor is dispatched"), NewActor.bDispatchActor);
	TestTrue(TEXT("A newly active actor always scans its current components"), NewActor.bScanComponents);

	const FOwnerDecision NoRevision = EvaluateOwner(EMode::EnsureActive, true, false, 0, 0);
	TestFalse(TEXT("An active actor is not redundantly dispatched"), NoRevision.bDispatchActor);
	TestTrue(TEXT("A missing component snapshot forces discovery"), NoRevision.bScanComponents);

	const FOwnerDecision Stable = EvaluateOwner(EMode::EnsureActive, true, true, 11, 11);
	TestFalse(TEXT("A stable active actor is not dispatched"), Stable.bDispatchActor);
	TestFalse(TEXT("An unchanged component revision skips the whole component scan"), Stable.bScanComponents);

	const FOwnerDecision Changed = EvaluateOwner(EMode::EnsureActive, true, true, 11, 12);
	TestFalse(TEXT("A component revision change does not resend the owner"), Changed.bDispatchActor);
	TestTrue(TEXT("A component revision change re-enables component discovery"), Changed.bScanComponents);

	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRelevancySavePolicy_DispatchSemantics,
	"RepMultiThreads.RelevancySavePolicy.DispatchSemantics",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRelevancySavePolicy_DispatchSemantics::RunTest(const FString&)
{
	const FOwnerDecision ExplicitSave = EvaluateOwner(EMode::DispatchAlways, true, true, 21, 21);
	TestTrue(TEXT("Explicit saves still dispatch an already-active actor"), ExplicitSave.bDispatchActor);
	TestTrue(TEXT("Explicit saves still scan components at a stable revision"), ExplicitSave.bScanComponents);

	TestTrue(TEXT("Explicit saves still dispatch an already-active component"),
		ShouldDispatchComponent(EMode::DispatchAlways, true));
	TestFalse(TEXT("Ensure mode skips an already-active component"),
		ShouldDispatchComponent(EMode::EnsureActive, true));
	TestTrue(TEXT("Ensure mode dispatches a newly discovered component"),
		ShouldDispatchComponent(EMode::EnsureActive, false));

	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
