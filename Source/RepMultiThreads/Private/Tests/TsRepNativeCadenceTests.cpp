// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "GameNetDriver.h"
#include "TsRepIdleAck.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepIdleAckTest,
	"RepMultiThreads.Driver.IdleAckCoalescing",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepIdleAckTest::RunTest(const FString&)
{
	using namespace TsRepIdleAck;
	TestTrue(TEXT("Empty receive"), IsIdle(false, false, true, false, false));
	TestTrue(TEXT("Repeated empty receive"), IsIdle(true, true, true, false, false));
	TestFalse(TEXT("Pending bunch wins"), IsIdle(true, false, true, false, false));
	TestFalse(TEXT("Incoming gameplay"), IsIdle(false, false, true, true, false));
	TestFalse(TEXT("Incoming loss"), IsIdle(false, false, true, false, true));
	TestFalse(TEXT("Rejected packet"), IsIdle(false, false, false, false, false));
	TestFalse(TEXT("An explicit NAK ends idle coalescing"), IsIdle(true, true, false, false, false));
	TestTrue(TEXT("Within interval"), CanWait(true, false, false, .01, .05));
	TestFalse(TEXT("Queued data"), CanWait(true, true, false, .01, .05));
	TestFalse(TEXT("Explicit flush"), CanWait(true, false, true, .01, .05));
	TestFalse(TEXT("Expired"), CanWait(true, false, false, .05, .05));
	TestFalse(TEXT("Disabled"), CanWait(true, false, false, 0, 0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepNativeCadenceTest,
	"RepMultiThreads.Driver.NativeActorPassOncePerSecond",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepNativeCadenceTest::RunTest(const FString&)
{
	FTsRepNativeCadence First, Second;
	float Delta = 0.f;
	TestTrue(TEXT("First connection opens immediately"), First.Advance(5.0, .01f, Delta));
	TestTrue(TEXT("A second driver owns a separate clock"), Second.Advance(5.5, .02f, Delta));
	for (int32 Frame = 1; Frame <= 300; ++Frame)
	{
		const bool bDue = First.Advance(5.0 + Frame / 30.0, 1.f / 30, Delta);
		TestEqual(TEXT("One native pass every 30 frames at 30 Hz"), bDue, Frame % 30 == 0);
		if (bDue) TestTrue(TEXT("Native pass receives elapsed game time"), FMath::IsNearlyEqual(Delta, 1.f));
	}
	TestEqual(TEXT("Startup plus ten passes"), First.Passes, uint64(11));
	TestTrue(TEXT("A long hitch permits a single pass"), First.Advance(26.2, 11.2f, Delta));
	TestFalse(TEXT("No catch-up burst"), First.Advance(26.3, .1f, Delta));
	TestTrue(TEXT("Resume normal schedule"), First.Advance(27.2, .9f, Delta));
	return true;
}
#endif
