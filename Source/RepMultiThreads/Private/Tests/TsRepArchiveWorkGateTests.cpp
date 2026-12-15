// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Misc/AutomationTest.h"
#include "TsRepArchive.h"
#include "TsRepCandidateWorkGate.h"
#include "TsRepRPCArchive.h"
#include "TsRepThread.h"
#include "Structs/NetGUIDStructs.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepArchiveWorkGate_StateCoverage,
	"RepMultiThreads.ArchiveWorkGate.StateCoverage",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepArchiveWorkGate_StateCoverage::RunTest(const FString&)
{
	constexpr uint64 PlayerId = 1001;
	FTsRepArchive Archive;

	TestTrue(TEXT("An absent player entry still needs first-send initialization"),
		Archive.NeedsReplicationEvaluation(PlayerId));

	Archive.SetReplicationEvaluationStateForTest(PlayerId, true, false, false, false);
	TestFalse(TEXT("An initialized clean player is culled"),
		Archive.NeedsReplicationEvaluation(PlayerId));

	Archive.SetReplicationEvaluationStateForTest(PlayerId, true, false, true, false);
	TestTrue(TEXT("A changed property requires evaluation"),
		Archive.NeedsReplicationEvaluation(PlayerId));

	Archive.SetReplicationEvaluationStateForTest(PlayerId, true, false, false, true);
	TestTrue(TEXT("A pending LOD property remains eligible for reactivation"),
		Archive.NeedsReplicationEvaluation(PlayerId));

	FChangeListData PendingState;
	PendingState.Add(false);
	PendingState.SetPending(0, true);
	PendingState.ReactivatePendingChange(0);
	TestTrue(TEXT("Disabling LOD reactivates a deferred property"), PendingState.HasChanged());
	TestFalse(TEXT("Reactivating a deferred property clears its pending state"), PendingState.HasPendingChange());

	Archive.SetReplicationEvaluationStateForTest(PlayerId, false, false, false, false);
	TestTrue(TEXT("A state-less unacked entry reproduces first-send behavior"),
		Archive.NeedsReplicationEvaluation(PlayerId));

	Archive.SetReplicationEvaluationStateForTest(PlayerId, false, true, false, false);
	TestFalse(TEXT("The historical acked-without-state edge remains clean"),
		Archive.NeedsReplicationEvaluation(PlayerId));

	Archive.ClearReplicationEvaluationStateForTest(PlayerId);
	TestTrue(TEXT("Removing the player makes a reconnect eligible for initialization"),
		Archive.NeedsReplicationEvaluation(PlayerId));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepArchiveWorkGate_RelevancyReentry,
	"RepMultiThreads.ArchiveWorkGate.RelevancyReentry",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepArchiveWorkGate_RelevancyReentry::RunTest(const FString&)
{
	constexpr uint64 PlayerId = 1001;
	FTsRepArchive Archive;
	Archive.SetReplicationEvaluationStateForTest(PlayerId, true, false, false, false);
	const bool bCleanArchiveNeedsWork = Archive.NeedsReplicationEvaluation(PlayerId);
	TestFalse(TEXT("Fixture is an initialized clean archive"), bCleanArchiveNeedsWork);

	TestTrue(TEXT("A clean previously irrelevant object still evaluates relevance re-entry"),
		TsRepCandidateWorkGate::ShouldEvaluate(bCleanArchiveNeedsWork, false, false));
	TestFalse(TEXT("A clean object with established relevancy is culled"),
		TsRepCandidateWorkGate::ShouldEvaluate(bCleanArchiveNeedsWork, true, false));
	TestFalse(TEXT("A clean replay object retains the always-relevant fast path"),
		TsRepCandidateWorkGate::ShouldEvaluate(bCleanArchiveNeedsWork, false, true));

	Archive.SetReplicationEvaluationStateForTest(PlayerId, true, false, true, false);
	TestTrue(TEXT("Dirty state always evaluates regardless of established relevancy"),
		TsRepCandidateWorkGate::ShouldEvaluate(
			Archive.NeedsReplicationEvaluation(PlayerId), true, false));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepArchiveWorkGate_ChangeListCountIntegrity,
	"RepMultiThreads.ArchiveWorkGate.ChangeListCountIntegrity",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepArchiveWorkGate_ChangeListCountIntegrity::RunTest(const FString&)
{
	FChangeListData State;
	State.Add(false);
	State.Add(true);
	State.Add(true);
	TestTrue(TEXT("Two changed bits are tracked"), State.HasChanged());
	TestTrue(TEXT("Initial tracked counts match their bit arrays"), State.TrackedCountsMatchBitArraysForTest());

	State.Set(1, false);
	TestTrue(TEXT("Clearing one of two changed bits leaves work"), State.HasChanged());
	State.Set(1, false);
	TestTrue(TEXT("An idempotent clear leaves the count unchanged"), State.HasChanged());
	State.Set(2, false);
	TestFalse(TEXT("Clearing the final changed bit clears the predicate"), State.HasChanged());
	TestTrue(TEXT("Changed clears keep the tracked count exact"), State.TrackedCountsMatchBitArraysForTest());

	State.Set(0, true);
	State.Set(0, true);
	State.SetPending(1, true);
	State.SetPending(2, true);
	State.SetPending(1, false);
	TestTrue(TEXT("Clearing one of two pending bits leaves pending work"), State.HasPendingChange());
	State.MoveChangedToPending(0);
	TestFalse(TEXT("Deferring the only changed bit clears changed work"), State.HasChanged());
	TestTrue(TEXT("Deferring a changed bit records pending work"), State.HasPendingChange());
	State.SetPending(2, false);
	TestTrue(TEXT("The deferred bit remains after another pending bit is cleared"), State.HasPendingChange());
	State.ReactivatePendingChange(0);
	TestTrue(TEXT("Reactivation restores changed work"), State.HasChanged());
	TestFalse(TEXT("Reactivation clears the final pending bit"), State.HasPendingChange());
	TestTrue(TEXT("LOD transitions preserve both tracked counts"), State.TrackedCountsMatchBitArraysForTest());

	State.SetPending(1, true);
	State.Set(1, true);
	TestFalse(TEXT("Set clears pending state while marking the property changed"), State.HasPendingChange());
	TestTrue(TEXT("Set's combined transition preserves both counts"), State.TrackedCountsMatchBitArraysForTest());

	const FChangeListData Copy = State;
	TestTrue(TEXT("Copied state retains consistent tracked counts"), Copy.TrackedCountsMatchBitArraysForTest());
	State.Empty(3);
	TestFalse(TEXT("Empty clears changed work"), State.HasChanged());
	TestFalse(TEXT("Empty clears pending work"), State.HasPendingChange());
	TestTrue(TEXT("Empty resets both tracked counts"), State.TrackedCountsMatchBitArraysForTest());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepArchiveWorkGate_DeferredChangeAge,
	"RepMultiThreads.ArchiveWorkGate.DeferredChangeAge",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepArchiveWorkGate_DeferredChangeAge::RunTest(const FString&)
{
	FChangeListData State;
	State.Add(true);
	TestFalse(TEXT("Initial state is immediately eligible"), State.ShouldDefer(0, 0.01, 1.f, .5f));
	TestTrue(TEXT("Zero factor suppresses an initial update"), State.ShouldDefer(0, 0.01, 0.f, .5f));
	State.MarkSerialized(0, 3.0);
	State.Set(0, true);
	for (int32 Update = 0; Update < 3; ++Update)
	{
		State.MoveChangedToPending(0);
		State.Set(0, true);
		TestTrue(TEXT("The minimum interval is preserved"), State.ShouldDefer(0, 3.49, 1.f, .5f));
		TestTrue(TEXT("The newest value is eligible for evaluation"), State.HasChanged() && !State.HasPendingChange());
	}
	State.MoveChangedToPending(0);
	State.ReactivatePendingChange(0);
	TestFalse(TEXT("Continuous writes do not postpone delivery"), State.ShouldDefer(0, 3.5, 1.f, .5f));
	TestTrue(TEXT("A lower factor still extends the interval"), State.ShouldDefer(0, 3.5, .5f, .5f));
	State.MarkSerialized(0, 3.5);
	State.Set(0, true);
	TestTrue(TEXT("Successful output starts the next interval"), State.ShouldDefer(0, 3.51, 1.f, .5f));
	TestFalse(TEXT("A 10 Hz update is eligible in its first worker pass"), State.ShouldDefer(0, 3.6, 1.f, .01f));
	TestTrue(TEXT("Tracked counts remain accurate"), State.TrackedCountsMatchBitArraysForTest());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepArchiveWorkGate_CompactMaskModes,
	"RepMultiThreads.ArchiveWorkGate.CompactMaskModes",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepArchiveWorkGate_CompactMaskModes::RunTest(const FString&)
{
	// AddNetType permits at most 255 properties, making 32 bytes the exact largest dense mask.
	constexpr int32 DensePropertyCount = 255;
	FTsRepArchive DenseArchive;
	TBitArray<> DenseBits;
	for (int32 Index = 0; Index < DensePropertyCount; ++Index)
	{
		DenseArchive.AddNetType(
			FString::Printf(TEXT("DenseProperty_%03d"), Index), NS_Bool, Reliable_None);
		DenseBits.Add(true);
	}
	FBitWriter DenseWriter(4096, true);
	FString DenseDebug;
	const FTsRepChangedPropertyIndices DenseIndices = DenseArchive.InnerWrite(DenseBits, DenseWriter, DenseDebug);
	TestFalse(TEXT("The maximum-size dense mask writes without error"), DenseWriter.IsError());
	TestEqual(TEXT("Every dense property is returned as changed"), DenseIndices.Num(), DensePropertyCount);
	TestEqual(TEXT("Dense mode emits mode + mask + one byte per bool"),
		static_cast<int32>(DenseWriter.GetNumBits()), 1 + DensePropertyCount + DensePropertyCount * 8);
	TestFalse(TEXT("Dense mode is encoded by a zero first bit"), (DenseWriter.GetData()[0] & 1u) != 0);

	constexpr int32 SparsePropertyCount = 64;
	FTsRepArchive SparseArchive;
	TBitArray<> SparseBits;
	for (int32 Index = 0; Index < SparsePropertyCount; ++Index)
	{
		SparseArchive.AddNetType(
			FString::Printf(TEXT("SparseProperty_%03d"), Index), NS_Bool, Reliable_None);
		SparseBits.Add(false);
	}
	SparseBits[17] = true;
	FBitWriter SparseWriter(256, true);
	FString SparseDebug;
	const FTsRepChangedPropertyIndices SparseIndices = SparseArchive.InnerWrite(SparseBits, SparseWriter, SparseDebug);
	TestFalse(TEXT("The sparse mask writes without error"), SparseWriter.IsError());
	TestEqual(TEXT("Only the selected sparse property is returned"), SparseIndices.Num(), 1);
	// 1 mode bit + 7 count bits + 6 index bits + one serialized bool byte.
	TestEqual(TEXT("Sparse mode preserves its compact wire size"),
		static_cast<int32>(SparseWriter.GetNumBits()), 22);
	TestTrue(TEXT("Sparse mode is encoded by a one first bit"), (SparseWriter.GetData()[0] & 1u) != 0);

	constexpr int32 BoundaryPropertyCount = 8;
	FTsRepArchive BoundaryArchive;
	TBitArray<> BoundaryBits;
	for (int32 Index = 0; Index < BoundaryPropertyCount; ++Index)
	{
		BoundaryArchive.AddNetType(
			FString::Printf(TEXT("BoundaryProperty_%02d"), Index), NS_Bool, Reliable_None);
		BoundaryBits.Add(Index == 3);
	}
	FBitWriter BoundaryWriter(64, true);
	FString BoundaryDebug;
	BoundaryArchive.InnerWrite(BoundaryBits, BoundaryWriter, BoundaryDebug);
	// Sparse costs 1 mode + 4 count + 3 index bits; dense costs 1 mode + 8 mask bits.
	TestEqual(TEXT("A sparse/dense boundary chooses the one-bit-smaller sparse representation"),
		static_cast<int32>(BoundaryWriter.GetNumBits()), 16);
	TestTrue(TEXT("The exact boundary uses sparse mode"), (BoundaryWriter.GetData()[0] & 1u) != 0);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWriter_SegmentedEquality,
	"RepMultiThreads.ArchiveWorkGate.SegmentedWriterEquality",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepWriter_SegmentedEquality::RunTest(const FString&)
{
	const uint8 Prefix[] = { 0x11, 0x22, 0x33, 0x44 };
	const uint64 Suffix = 0x0102030405060708ULL;
	FTsRepWriter CachedWriter;
	CachedWriter.CopyFrom(Prefix, sizeof(Prefix));
	CachedWriter << Suffix;

	TestTrue(TEXT("Prefix plus suffix compares without a concatenation buffer"),
		CachedWriter.IsEqualWithSuffix(Prefix, sizeof(Prefix), &Suffix, sizeof(Suffix)));

	uint8 DifferentPrefix[] = { 0x11, 0x22, 0x33, 0x45 };
	TestFalse(TEXT("A different prefix is rejected"),
		CachedWriter.IsEqualWithSuffix(DifferentPrefix, sizeof(DifferentPrefix), &Suffix, sizeof(Suffix)));

	const uint64 DifferentSuffix = Suffix + 1;
	TestFalse(TEXT("A different suffix is rejected"),
		CachedWriter.IsEqualWithSuffix(Prefix, sizeof(Prefix), &DifferentSuffix, sizeof(DifferentSuffix)));
	TestFalse(TEXT("A different combined size is rejected"),
		CachedWriter.IsEqualWithSuffix(Prefix, sizeof(Prefix) - 1, &Suffix, sizeof(Suffix)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepPreparedWrite_FirstSendAndPendingSafety,
	"RepMultiThreads.PreparedWrite.FirstSendAndPendingSafety",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPreparedWrite_FirstSendAndPendingSafety::RunTest(const FString&)
{
	constexpr uint64 PlayerId = 2001;

	FTsRepArchive FirstSendArchive;
	FirstSendArchive.AddNetType(
		TEXT("OwnerOnly"), NS_Bool, Reliable_None, false, COND_AutonomousOnly);
	FirstSendArchive.SetReplicationEvaluationStateForTest(PlayerId, false, false, true, false);
	const FTsRepPreparedWrite FirstSend =
		FirstSendArchive.PrepareWriteForRecipient(PlayerId, false);
	TestEqual(TEXT("State-less unacked players retain the first-send fallback"),
		FirstSend.Status, ETsRepWritePreparationStatus::FallbackToLegacy);
	TestTrue(TEXT("First-send preparation does not discard an owner-only changed bit"),
		FirstSendArchive.HasAnyChanged(PlayerId));

	FTsRepArchive PendingArchive;
	PendingArchive.AddNetType(
		TEXT("OwnerOnly"), NS_Bool, Reliable_None, false, COND_AutonomousOnly);
	PendingArchive.SetReplicationEvaluationStateForTest(PlayerId, true, false, false, true);
	const FTsRepPreparedWrite PendingOnly =
		PendingArchive.PrepareWriteForRecipient(PlayerId, false);
	TestEqual(TEXT("A pending-only list exits before recipient filtering"),
		PendingOnly.Status, ETsRepWritePreparationStatus::NoChangeAfterLOD);
	TestTrue(TEXT("Recipient preparation preserves pending-only work for later LOD reactivation"),
		PendingArchive.NeedsReplicationEvaluation(PlayerId));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepPreparedWrite_RecipientFilterMatrix,
	"RepMultiThreads.PreparedWrite.RecipientFilterMatrix",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPreparedWrite_RecipientFilterMatrix::RunTest(const FString&)
{
	struct FFilterCase
	{
		const TCHAR* Label;
		ELifetimeCondition LifetimeCondition;
		ETsRepVisibleType VisibleType;
		bool bOwner;
		uint64 PlayerId;
		bool bExpectedReady;
	};

	constexpr uint64 PlayerId = 2002;
	const FFilterCase Cases[] =
	{
		{ TEXT("DefaultNonOwner"), COND_None, Visible_All, false, PlayerId, true },
		{ TEXT("AutonomousOwner"), COND_AutonomousOnly, Visible_All, true, PlayerId, true },
		{ TEXT("AutonomousNonOwner"), COND_AutonomousOnly, Visible_All, false, PlayerId, false },
		{ TEXT("SkipOwnerOwner"), COND_SkipOwner, Visible_All, true, PlayerId, false },
		{ TEXT("SkipOwnerNonOwner"), COND_SkipOwner, Visible_All, false, PlayerId, true },
		{ TEXT("NeverOwner"), COND_Never, Visible_All, true, PlayerId, false },
		{ TEXT("VisibleOwnerOwner"), COND_None, Visible_Owner, true, PlayerId, true },
		{ TEXT("VisibleOwnerNonOwner"), COND_None, Visible_Owner, false, PlayerId, false },
		{ TEXT("VisibleNotOwnerOwner"), COND_None, Visible_NotOwner, true, PlayerId, false },
		{ TEXT("VisibleNotOwnerNonOwner"), COND_None, Visible_NotOwner, false, PlayerId, true },
		{ TEXT("ReplayBypassesNever"), COND_Never, Visible_Owner, false, REPLAY_CLIENT_UNIQUE_ID, true },
	};

	for (const FFilterCase& FilterCase : Cases)
	{
		FTsRepArchive Archive;
		Archive.AddNetType(TEXT("Value"), NS_Bool, Reliable_None, false,
			FilterCase.LifetimeCondition, FilterCase.VisibleType);
		Archive.SetReplicationEvaluationStateForTest(
			FilterCase.PlayerId, true, false, true, false);

		const FTsRepPreparedWrite Prepared = Archive.PrepareWriteForRecipient(
			FilterCase.PlayerId, FilterCase.bOwner);
		const ETsRepWritePreparationStatus ExpectedStatus = FilterCase.bExpectedReady
			? ETsRepWritePreparationStatus::Ready
			: ETsRepWritePreparationStatus::AllRecipientFiltered;
		const FString StatusLabel = FString::Printf(TEXT("%s uses the legacy recipient predicate"),
			FilterCase.Label);
		TestEqual(*StatusLabel, Prepared.Status, ExpectedStatus);
		const FString WorkLabel = FString::Printf(TEXT("%s leaves the expected changed state"),
			FilterCase.Label);
		TestEqual(*WorkLabel, Archive.HasAnyChanged(FilterCase.PlayerId), FilterCase.bExpectedReady);
	}

	// Reliability is intentionally computed before recipient filtering. A filtered Reliable_All bit
	// therefore retains the legacy conservative bNeedAck result for any other serialized property.
	FTsRepArchive ReliableFilteredArchive;
	ReliableFilteredArchive.AddNetType(
		TEXT("ReliableOwnerOnly"), NS_Bool, Reliable_All, false, COND_AutonomousOnly);
	ReliableFilteredArchive.SetReplicationEvaluationStateForTest(PlayerId, true, false, true, false);
	uint32 BytesSkipped = 0;
	TestTrue(TEXT("Reliable detection observes the pre-filter changed mask"),
		ReliableFilteredArchive.ApplyLODFactorAndCheckReliable(
			PlayerId, 1.0f, false, BytesSkipped));
	const FTsRepPreparedWrite ReliableFiltered =
		ReliableFilteredArchive.PrepareWriteForRecipient(PlayerId, false);
	TestEqual(TEXT("Recipient filtering still removes that reliable owner-only bit"),
		ReliableFiltered.Status, ETsRepWritePreparationStatus::AllRecipientFiltered);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepPreparedWrite_LegacyEquivalenceAndOutcomes,
	"RepMultiThreads.PreparedWrite.LegacyEquivalenceAndOutcomes",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPreparedWrite_LegacyEquivalenceAndOutcomes::RunTest(const FString&)
{
	constexpr uint64 PlayerId = 2003;
	auto ConfigureEligibleArchive = [PlayerId](FTsRepArchive& Archive)
	{
		Archive.AddNetType(TEXT("Value"), NS_Bool, Reliable_None, false, COND_SkipOwner);
		Archive.SetReplicationEvaluationStateForTest(PlayerId, true, false, true, false);
	};

	FTsRepArchive LegacyArchive;
	ConfigureEligibleArchive(LegacyArchive);
	FBitWriter LegacyWriter(0, true);
	ETsRepDeltaWriteOutcome LegacyOutcome = ETsRepDeltaWriteOutcome::NotAttempted;
	TSREP_DEBUG_STR_LOCAL(LegacyDebugStr);
	const ETsWriteStatus LegacyStatus = LegacyArchive.Write(
		PlayerId, LegacyWriter, false, &LegacyOutcome TSREP_DEBUG_STR_TAIL(LegacyDebugStr));

	FTsRepArchive PreparedArchive;
	ConfigureEligibleArchive(PreparedArchive);
	const FTsRepPreparedWrite Prepared =
		PreparedArchive.PrepareWriteForRecipient(PlayerId, false);
	TestTrue(TEXT("Eligible established state produces a consumable prepared token"),
		Prepared.IsReadyFor(&PreparedArchive, PlayerId));
	TestTrue(TEXT("Prepared token binds the recipient-filter selector"),
		Prepared.IsReadyFor(&PreparedArchive, PlayerId, false));
	TestFalse(TEXT("Prepared token rejects a different recipient-filter selector"),
		Prepared.IsReadyFor(&PreparedArchive, PlayerId, true));
	FBitWriter PreparedWriter(0, true);
	ETsRepDeltaWriteOutcome PreparedOutcome = ETsRepDeltaWriteOutcome::NotAttempted;
	TSREP_DEBUG_STR_LOCAL(PreparedDebugStr);
	const ETsWriteStatus PreparedStatus = PreparedArchive.WritePrepared(
		PlayerId, PreparedWriter, false, Prepared, &PreparedOutcome
		TSREP_DEBUG_STR_TAIL(PreparedDebugStr));

	TestEqual(TEXT("Prepared and legacy writes return the same success status"),
		PreparedStatus, LegacyStatus);
	TestEqual(TEXT("Legacy write reports serialization"),
		LegacyOutcome, ETsRepDeltaWriteOutcome::Serialized);
	TestEqual(TEXT("Prepared write reports serialization"),
		PreparedOutcome, ETsRepDeltaWriteOutcome::Serialized);
	TestEqual(TEXT("Prepared and legacy writes emit the same number of bits"),
		PreparedWriter.GetNumBits(), LegacyWriter.GetNumBits());
	TestEqual(TEXT("Prepared and legacy writes emit the same number of bytes"),
		PreparedWriter.GetNumBytes(), LegacyWriter.GetNumBytes());
	if (LegacyWriter.GetNumBytes() > 0)
	{
		TestTrue(TEXT("Prepared and legacy wire bytes are identical"),
			FMemory::Memcmp(PreparedWriter.GetData(), LegacyWriter.GetData(),
				LegacyWriter.GetNumBytes()) == 0);
	}

	FTsRepArchive FilteredArchive;
	FilteredArchive.AddNetType(
		TEXT("OwnerOnly"), NS_Bool, Reliable_None, false, COND_AutonomousOnly);
	FilteredArchive.SetReplicationEvaluationStateForTest(PlayerId, true, false, true, false);
	FBitWriter FilteredWriter(0, true);
	ETsRepDeltaWriteOutcome FilteredOutcome = ETsRepDeltaWriteOutcome::NotAttempted;
	TSREP_DEBUG_STR_LOCAL(FilteredDebugStr);
	const ETsWriteStatus FilteredStatus = FilteredArchive.Write(
		PlayerId, FilteredWriter, false, &FilteredOutcome TSREP_DEBUG_STR_TAIL(FilteredDebugStr));
	TestEqual(TEXT("Legacy A/B path still returns no write when every property is filtered"),
		FilteredStatus, WriteStatus_None);
	TestEqual(TEXT("Legacy A/B path classifies recipient-filtered failures"),
		FilteredOutcome, ETsRepDeltaWriteOutcome::AllRecipientFiltered);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepPreparedWrite_OutcomeFunnels,
	"RepMultiThreads.PreparedWrite.OutcomeFunnels",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPreparedWrite_OutcomeFunnels::RunTest(const FString&)
{
	FTsRepArchiveWriteOutcomeCounts Counts;
	const ETsRepArchivePushOutcome Outcomes[] =
	{
		ETsRepArchivePushOutcome::NoChangeAfterLOD,
		ETsRepArchivePushOutcome::AllRecipientFiltered,
		ETsRepArchivePushOutcome::InitFailedOrNoProperties,
		ETsRepArchivePushOutcome::InnerWriteEmpty,
		ETsRepArchivePushOutcome::EmptyWriter,
		ETsRepArchivePushOutcome::InvalidGuid,
		ETsRepArchivePushOutcome::Unreachable,
		ETsRepArchivePushOutcome::OtherFailure,
		ETsRepArchivePushOutcome::SerializedDedupSuppressed,
		ETsRepArchivePushOutcome::SerializedQueued,
	};
	for (const ETsRepArchivePushOutcome Outcome : Outcomes)
	{
		Counts.Record(Outcome);
	}

	TestTrue(TEXT("Every attempted write belongs to exactly one exclusive outcome bucket"),
		Counts.IsAttemptFunnelClosed(UE_ARRAY_COUNT(Outcomes)));
	TestTrue(TEXT("Serialized writes split exactly into dedup-suppressed and queued buckets"),
		Counts.IsSerializedFunnelClosed());
	TestEqual(TEXT("The two serialized dispositions contribute to Serialized"), Counts.Serialized, 2);
	TestEqual(TEXT("One serialized write was dedup-suppressed"), Counts.DedupSuppressed, 1);
	TestEqual(TEXT("One serialized write was queued"), Counts.Queued, 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRPCArchiveWorkGate_OutboundKinds,
	"RepMultiThreads.ArchiveWorkGate.RPCOutboundKinds",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepRPCArchiveWorkGate_OutboundKinds::RunTest(const FString&)
{
	FTsRepRPCArchive Archive;
	TestFalse(TEXT("A new RPC archive has no outbound work"), Archive.HasPendingOutboundWork());

	FTsRepNetGUIDPairData Mapping;
	Mapping.DSPort = 7777;
	Mapping.NetGUID.ObjectId = 11;
	Mapping.OuterNetGUID.ObjectId = 10;
	Archive.PushGUID(Mapping);
	TestTrue(TEXT("A NetGUID-only archive remains eligible for Archive4/5"),
		Archive.HasPendingOutboundWork());
	TestEqual(TEXT("NetGUID work does not change the payload-record count"),
		Archive.GetDataListCount(), static_cast<SIZE_T>(0));
	TestEqual(TEXT("The NetGUID record is independently observable"),
		Archive.GetNetGUIDDataListCount(), static_cast<SIZE_T>(1));

	Archive.ClearData();
	TestFalse(TEXT("ClearData removes every outbound-work kind"), Archive.HasPendingOutboundWork());

	const uint8 Payload = 0x5a;
	Archive.PushRPCData(
		&Payload, sizeof(Payload), 17, ETsRPCReliability::Unreliable, false,
		EServerRawDataType::DataType_None TSREP_DEBUG_STR_TAIL(TEXT("UnreliableWorkGateTest")));
	TestEqual(TEXT("Unreliable payloads are routed only to the budgeted regular list"),
		Archive.DataListMap.Num(), 1);
	TestEqual(TEXT("Unreliable payloads never enter the reliable list"),
		Archive.DataListMap_Reliable.Num(), 0);

	Archive.ClearData();
	Archive.PushRPCData(
		&Payload, sizeof(Payload), 18, ETsRPCReliability::ReliableToAll, false,
		EServerRawDataType::DataType_None TSREP_DEBUG_STR_TAIL(TEXT("ReliableWorkGateTest")));
	TestEqual(TEXT("Reliable payloads never enter the budgeted regular list"),
		Archive.DataListMap.Num(), 0);
	TestEqual(TEXT("Reliable payloads are routed only to the reliable list"),
		Archive.DataListMap_Reliable.Num(), 1);
	Archive.PushRPCData(
		&Payload, sizeof(Payload), 19, ETsRPCReliability::ReliableToOwner, false,
		EServerRawDataType::DataType_None TSREP_DEBUG_STR_TAIL(TEXT("OwnerReliableWorkGateTest")));
	TestEqual(TEXT("Owner-reliable payloads use the same unbudgeted reliable list"),
		Archive.DataListMap_Reliable.Num(), 2);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
