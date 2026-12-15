#include "GameNetDriver.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS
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
