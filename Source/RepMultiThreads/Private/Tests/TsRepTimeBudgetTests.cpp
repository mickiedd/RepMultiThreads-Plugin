// Automation tests for fair shared-pool budget allocation.
// Console shortcut: Automation RunTests RepMultiThreads.TimeBudget

#include "Misc/AutomationTest.h"
#include "TsRepTimeBudget.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepTimeBudget_FairShare,
	"RepMultiThreads.TimeBudget.FairShare",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepTimeBudget_FairShare::RunTest(const FString&)
{
	const FTsRepSharedBudgetAllocation Allocation = TsRepTimeBudget::CalculateSharedFairAllocation(
		0.010f, 0.002, 4, 0.005f);
	TestTrue(TEXT("Remaining pool"), FMath::IsNearlyEqual(Allocation.RemainingSeconds, 0.008f));
	TestTrue(TEXT("Fair share"), FMath::IsNearlyEqual(Allocation.FairShareSeconds, 0.002f));
	TestTrue(TEXT("Assigned share"), FMath::IsNearlyEqual(Allocation.AssignedSeconds, 0.002f));
	TestFalse(TEXT("Pool remains available"), Allocation.bPoolExhausted);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepTimeBudget_CapAndRemainder,
	"RepMultiThreads.TimeBudget.CapAndRemainder",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepTimeBudget_CapAndRemainder::RunTest(const FString&)
{
	const FTsRepSharedBudgetAllocation Capped = TsRepTimeBudget::CalculateSharedFairAllocation(
		0.010f, 0.001, 1, 0.005f);
	TestTrue(TEXT("Per-connection cap applies"), FMath::IsNearlyEqual(Capped.AssignedSeconds, 0.005f));
	TestTrue(TEXT("Assignment stays within remainder"), Capped.AssignedSeconds <= Capped.RemainingSeconds);

	const FTsRepSharedBudgetAllocation TinyRemainder = TsRepTimeBudget::CalculateSharedFairAllocation(
		0.010f, 0.0099, 1, 0.005f);
	TestTrue(TEXT("Tiny assignment stays within remainder"), TinyRemainder.AssignedSeconds <= TinyRemainder.RemainingSeconds);
	TestTrue(TEXT("Tiny remainder is still usable"), TinyRemainder.AssignedSeconds > 0.0f);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepTimeBudget_InvalidInputs,
	"RepMultiThreads.TimeBudget.InvalidInputs",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepTimeBudget_InvalidInputs::RunTest(const FString&)
{
	const FTsRepSharedBudgetAllocation Exhausted = TsRepTimeBudget::CalculateSharedFairAllocation(
		-1.0f, -1.0, 10, -1.0f);
	TestTrue(TEXT("Negative inputs produce no assignment"), FMath::IsNearlyZero(Exhausted.AssignedSeconds));
	TestTrue(TEXT("Invalid pool is exhausted"), Exhausted.bPoolExhausted);

	const FTsRepSharedBudgetAllocation NoPlayers = TsRepTimeBudget::CalculateSharedFairAllocation(
		0.010f, 0.0, 0, 0.005f);
	TestTrue(TEXT("No players produce no assignment"), FMath::IsNearlyZero(NoPlayers.AssignedSeconds));
	TestTrue(TEXT("No-player allocation is exhausted"), NoPlayers.bPoolExhausted);
	return true;
}
