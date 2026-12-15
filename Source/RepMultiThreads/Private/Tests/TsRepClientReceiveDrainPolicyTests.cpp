// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Regression coverage for the bounded client UDP receive drain.

#include "Misc/AutomationTest.h"
#include "TsRepClientReceiveDrainPolicy.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FTsRepClientReceiveDrainPolicy_DrainsBurst,
    "RepMultiThreads.Reliability.ClientReceiveDrain.DrainsBurst",
    EAutomationTestFlags_ApplicationContextMask |
        EAutomationTestFlags::ProductFilter)

bool FTsRepClientReceiveDrainPolicy_DrainsBurst::RunTest(const FString &) {
  int32 PacketsAvailable = 9;
  const int32 NumDrained =
      TsRepClientReceiveDrainPolicy::DrainUntilEmptyOrBudget(
          64, [&PacketsAvailable]() {
            if (PacketsAvailable <= 0) {
              return false;
            }
            --PacketsAvailable;
            return true;
          });

  TestEqual(TEXT("One tick drains every packet in a short burst"), NumDrained,
            9);
  TestEqual(TEXT("The simulated socket queue is empty"), PacketsAvailable, 0);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FTsRepClientReceiveDrainPolicy_StopsAtBudget,
    "RepMultiThreads.Reliability.ClientReceiveDrain.StopsAtBudget",
    EAutomationTestFlags_ApplicationContextMask |
        EAutomationTestFlags::ProductFilter)

bool FTsRepClientReceiveDrainPolicy_StopsAtBudget::RunTest(const FString &) {
  int32 PacketsAvailable = 100;
  const int32 NumDrained =
      TsRepClientReceiveDrainPolicy::DrainUntilEmptyOrBudget(
          7, [&PacketsAvailable]() {
            --PacketsAvailable;
            return true;
          });

  TestEqual(TEXT("The per-tick fairness budget is exact"), NumDrained, 7);
  TestEqual(TEXT("Packets beyond the budget remain queued for the next tick"),
            PacketsAvailable, 93);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FTsRepClientReceiveDrainPolicy_SanitizesConfiguration,
    "RepMultiThreads.Reliability.ClientReceiveDrain.SanitizesConfiguration",
    EAutomationTestFlags_ApplicationContextMask |
        EAutomationTestFlags::ProductFilter)

bool FTsRepClientReceiveDrainPolicy_SanitizesConfiguration::RunTest(
    const FString &) {
  TestEqual(TEXT("Zero uses the safe default"),
            TsRepClientReceiveDrainPolicy::ResolvePacketBudget(0),
            TsRepClientReceiveDrainPolicy::DefaultPacketBudget);
  TestEqual(TEXT("Negative values use the safe default"),
            TsRepClientReceiveDrainPolicy::ResolvePacketBudget(-1),
            TsRepClientReceiveDrainPolicy::DefaultPacketBudget);
  TestEqual(TEXT("Excessive values are bounded"),
            TsRepClientReceiveDrainPolicy::ResolvePacketBudget(
                TsRepClientReceiveDrainPolicy::MaxPacketBudget + 1),
            TsRepClientReceiveDrainPolicy::MaxPacketBudget);
  return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
    FTsRepClientReceiveDrainPolicy_WatermarkMismatchWinsBatchOrdering,
    "RepMultiThreads.Reliability.ClientReceiveDrain.WatermarkMismatchWinsBatchOrdering",
    EAutomationTestFlags_ApplicationContextMask |
        EAutomationTestFlags::ProductFilter)

bool FTsRepClientReceiveDrainPolicy_WatermarkMismatchWinsBatchOrdering::RunTest(
    const FString &) {
  TsRepClientReceiveDrainPolicy::FReceiveBatchRecoveryDecision AcceptedThenMismatch;
  AcceptedThenMismatch.NoteAcceptedReceive(7);
  AcceptedThenMismatch.NoteWatermarkMismatch();
  TestFalse(TEXT("A later watermark mismatch cancels earlier recovery"),
            AcceptedThenMismatch.bShouldCommitRecovery);
  TestTrue(TEXT("A later watermark mismatch keeps the forced Hello sticky"),
           AcceptedThenMismatch.bForceHello);

  TsRepClientReceiveDrainPolicy::FReceiveBatchRecoveryDecision MismatchThenAccepted;
  MismatchThenAccepted.NoteWatermarkMismatch();
  MismatchThenAccepted.NoteAcceptedReceive(8);
  TestFalse(TEXT("A later valid datagram cannot cancel the forced Hello"),
            MismatchThenAccepted.bShouldCommitRecovery);
  TestEqual(TEXT("A forced Hello retains no stale recovery generation"),
            MismatchThenAccepted.AcceptedSessionGeneration, uint32(0));
  return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
