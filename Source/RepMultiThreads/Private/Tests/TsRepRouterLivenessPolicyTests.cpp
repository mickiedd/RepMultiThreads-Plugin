// Copyright 2026 Mickie Zhou. All Rights Reserved.

#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "TsRepRouterLivenessPolicy.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRouterLivenessPolicyTest,
	"RepMultiThreads.Router.Liveness.StallGrace",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::EngineFilter)

bool FTsRepRouterLivenessPolicyTest::RunTest(const FString& Parameters)
{
	(void)Parameters;
	TestFalse(TEXT("The first heartbeat pass is not treated as a stall"),
		TsRepRouterLivenessPolicy::ShouldDeferDeadSlaveSweep(0.0, 100.0, 2.0));
	TestFalse(TEXT("A normal heartbeat interval preserves regular eviction"),
		TsRepRouterLivenessPolicy::ShouldDeferDeadSlaveSweep(100.0, 101.99, 2.0));
	TestTrue(TEXT("A router gap beyond tolerance gets one grace interval"),
		TsRepRouterLivenessPolicy::ShouldDeferDeadSlaveSweep(100.0, 102.01, 2.0));
	TestFalse(TEXT("A non-monotonic clock sample is not a stall"),
		TsRepRouterLivenessPolicy::ShouldDeferDeadSlaveSweep(100.0, 99.0, 2.0));
	TestTrue(TEXT("A non-positive configured tolerance still has a finite guard"),
		TsRepRouterLivenessPolicy::ShouldDeferDeadSlaveSweep(100.0, 100.11, 0.0));

	using TsRepRouterLivenessPolicy::FSlaveLiveness;
	FSlaveLiveness SilentSlave;
	SilentSlave.RecordActivity(100.0);
	TestTrue(TEXT("The ordinary timeout includes its exact boundary"), SilentSlave.IsAlive(102.0, 2.0));
	TestFalse(TEXT("A slave-only pause still expires without a Lord stall"), SilentSlave.IsAlive(102.01, 2.0));
	TestTrue(TEXT("The first Lord stall grants an expired slave grace"), SilentSlave.TryGrantStallGrace(103.0, 2.0));
	TestTrue(TEXT("The slave survives the recovery sweep"), SilentSlave.IsAlive(103.0, 2.0));
	TestTrue(TEXT("Grace includes its exact deadline"), SilentSlave.IsAlive(105.0, 2.0));
	TestFalse(TEXT("Grace expires during normal sweeps without new traffic"), SilentSlave.IsAlive(105.01, 2.0));

	double PreviousSweepSeconds = 103.0;
	const double RepeatedStallTimes[] = {106.0, 109.0, 112.0};
	for (const double NowSeconds : RepeatedStallTimes)
	{
		TestTrue(TEXT("Each repeated stall exceeds the tolerance"),
			TsRepRouterLivenessPolicy::ShouldDeferDeadSlaveSweep(PreviousSweepSeconds, NowSeconds, 2.0));
		TestFalse(TEXT("Repeated stalls cannot rearm a silent slave"), SilentSlave.TryGrantStallGrace(NowSeconds, 2.0));
		TestFalse(TEXT("The silent slave remains eligible for eviction"), SilentSlave.IsAlive(NowSeconds, 2.0));
		PreviousSweepSeconds = NowSeconds;
	}

	FSlaveLiveness RecoveringSlave;
	RecoveringSlave.RecordActivity(100.0);
	RecoveringSlave.TryGrantStallGrace(103.0, 2.0);
	RecoveringSlave.RecordActivity(103.5);
	TestTrue(TEXT("A received heartbeat preserves the recovered slave"), RecoveringSlave.IsAlive(105.4, 2.0));
	TestTrue(TEXT("New traffic rearms grace for a later independent stall"), RecoveringSlave.TryGrantStallGrace(106.0, 2.0));
	TestFalse(TEXT("Rearmed grace is still bounded"), RecoveringSlave.TryGrantStallGrace(109.0, 2.0));
	TestFalse(TEXT("The recovered slave expires if it subsequently goes silent"), RecoveringSlave.IsAlive(109.0, 2.0));

	FSlaveLiveness FreshSlave;
	FreshSlave.RecordActivity(103.0);
	TestFalse(TEXT("Traffic drained before the recovery sweep does not consume grace"), FreshSlave.TryGrantStallGrace(103.0, 2.0));
	TestTrue(TEXT("A later stall can still grant that slave grace"), FreshSlave.TryGrantStallGrace(106.0, 2.0));

	const double InvalidTolerances[] = {0.0, -1.0};
	for (const double ToleranceSeconds : InvalidTolerances)
	{
		FSlaveLiveness InvalidToleranceSlave;
		InvalidToleranceSlave.RecordActivity(100.0);
		TestTrue(TEXT("Non-positive tolerance uses the finite fallback for liveness"), InvalidToleranceSlave.IsAlive(100.05, ToleranceSeconds));
		TestTrue(TEXT("Non-positive tolerance permits one recovery interval"), InvalidToleranceSlave.TryGrantStallGrace(101.0, ToleranceSeconds));
		TestTrue(TEXT("Fallback grace survives its granting sweep"), InvalidToleranceSlave.IsAlive(101.0, ToleranceSeconds));
		TestFalse(TEXT("Fallback grace cannot be renewed"), InvalidToleranceSlave.TryGrantStallGrace(102.0, ToleranceSeconds));
		TestFalse(TEXT("Fallback grace also expires"), InvalidToleranceSlave.IsAlive(102.0, ToleranceSeconds));
	}
	return true;
}

#endif
