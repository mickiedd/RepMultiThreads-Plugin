// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

struct FRepStatsPlayerPingState
{
	uint8 Ping = 0;
	FIntVector Location = FIntVector::ZeroValue;
	bool bHasLocation = false;

	bool operator==(const FRepStatsPlayerPingState& Other) const
	{
		return Ping == Other.Ping
			&& Location == Other.Location
			&& bHasLocation == Other.bHasLocation;
	}

	bool operator!=(const FRepStatsPlayerPingState& Other) const
	{
		return !(*this == Other);
	}
};

struct FRepStatsPlayerPingUpsert
{
	uint64 PlayerId = 0;
	FRepStatsPlayerPingState State;
};

struct FRepStatsPlayerPingDeltaBatch
{
	TArray<FRepStatsPlayerPingUpsert> Upserts;
	TArray<uint64> RemovedPlayerIds;
	TArray<uint64> SelectedPlayerIds;

	int32 Num() const
	{
		return Upserts.Num() + RemovedPlayerIds.Num();
	}

	bool IsEmpty() const
	{
		return Num() == 0;
	}
};

/** Game-thread state machine that coalesces player telemetry into bounded deltas. */
class FRepStatsPlayerPingDeltaState
{
public:
	void Reconcile(const TMap<uint64, FRepStatsPlayerPingState>& CurrentPlayers)
	{
		for (const TPair<uint64, FRepStatsPlayerPingState>& Pair : CurrentPlayers)
		{
			const FRepStatsPlayerPingState* PublishedState = PublishedPlayers.Find(Pair.Key);
			if (PublishedState && *PublishedState == Pair.Value)
			{
				PendingMutations.Remove(Pair.Key);
				continue;
			}

			FPendingMutation& Mutation = FindOrAddMutation(Pair.Key);
			Mutation.bRemove = false;
			Mutation.State = Pair.Value;
		}

		for (const TPair<uint64, FRepStatsPlayerPingState>& Pair : PublishedPlayers)
		{
			if (!CurrentPlayers.Contains(Pair.Key))
			{
				FPendingMutation& Mutation = FindOrAddMutation(Pair.Key);
				Mutation.bRemove = true;
			}
		}

		TArray<uint64> MutationsToCancel;
		for (const TPair<uint64, FPendingMutation>& Pair : PendingMutations)
		{
			if (!CurrentPlayers.Contains(Pair.Key) && !PublishedPlayers.Contains(Pair.Key))
			{
				MutationsToCancel.Add(Pair.Key);
			}
		}
		for (const uint64 PlayerId : MutationsToCancel)
		{
			PendingMutations.Remove(PlayerId);
		}
	}

	FRepStatsPlayerPingDeltaBatch SelectBatch(const int32 MaxMutations = 10) const
	{
		FRepStatsPlayerPingDeltaBatch Batch;
		if (MaxMutations <= 0 || PendingMutations.Num() == 0)
		{
			return Batch;
		}

		struct FCandidate
		{
			uint64 PlayerId = 0;
			uint64 DirtyOrdinal = 0;
		};

		TArray<FCandidate> Lifecycle;
		TArray<FCandidate> Ordinary;
		Lifecycle.Reserve(PendingMutations.Num());
		Ordinary.Reserve(PendingMutations.Num());
		for (const TPair<uint64, FPendingMutation>& Pair : PendingMutations)
		{
			const bool bLifecycle = Pair.Value.bRemove || !PublishedPlayers.Contains(Pair.Key);
			(bLifecycle ? Lifecycle : Ordinary).Add({ Pair.Key, Pair.Value.DirtyOrdinal });
		}

		auto SortByAge = [](const FCandidate& A, const FCandidate& B)
		{
			return A.DirtyOrdinal < B.DirtyOrdinal;
		};
		Lifecycle.Sort(SortByAge);
		Ordinary.Sort(SortByAge);

		TArray<FCandidate> Selected;
		Selected.Reserve(FMath::Min(MaxMutations, PendingMutations.Num()));
		const int32 ReservedOrdinary = Ordinary.Num() > 0 ? FMath::Min(2, MaxMutations) : 0;
		const int32 InitialLifecycleCount = FMath::Min(Lifecycle.Num(), MaxMutations - ReservedOrdinary);
		for (int32 Index = 0; Index < InitialLifecycleCount; ++Index)
		{
			Selected.Add(Lifecycle[Index]);
		}

		const int32 InitialOrdinaryCount = FMath::Min(Ordinary.Num(), ReservedOrdinary);
		for (int32 Index = 0; Index < InitialOrdinaryCount; ++Index)
		{
			Selected.Add(Ordinary[Index]);
		}

		TArray<FCandidate> Remaining;
		for (int32 Index = InitialLifecycleCount; Index < Lifecycle.Num(); ++Index)
		{
			Remaining.Add(Lifecycle[Index]);
		}
		for (int32 Index = InitialOrdinaryCount; Index < Ordinary.Num(); ++Index)
		{
			Remaining.Add(Ordinary[Index]);
		}
		Remaining.Sort(SortByAge);
		for (const FCandidate& Candidate : Remaining)
		{
			if (Selected.Num() >= MaxMutations)
			{
				break;
			}
			Selected.Add(Candidate);
		}

		for (const FCandidate& Candidate : Selected)
		{
			const FPendingMutation& Mutation = PendingMutations.FindChecked(Candidate.PlayerId);
			Batch.SelectedPlayerIds.Add(Candidate.PlayerId);
			if (Mutation.bRemove)
			{
				Batch.RemovedPlayerIds.Add(Candidate.PlayerId);
			}
			else
			{
				Batch.Upserts.Add({ Candidate.PlayerId, Mutation.State });
			}
		}
		return Batch;
	}

	void CommitBatch(const FRepStatsPlayerPingDeltaBatch& Batch)
	{
		for (const FRepStatsPlayerPingUpsert& Upsert : Batch.Upserts)
		{
			PublishedPlayers.Add(Upsert.PlayerId, Upsert.State);
		}
		for (const uint64 PlayerId : Batch.RemovedPlayerIds)
		{
			PublishedPlayers.Remove(PlayerId);
		}
		for (const uint64 PlayerId : Batch.SelectedPlayerIds)
		{
			PendingMutations.Remove(PlayerId);
		}
	}

	void CommitSnapshot(const TMap<uint64, FRepStatsPlayerPingState>& CurrentPlayers)
	{
		PublishedPlayers = CurrentPlayers;
		PendingMutations.Reset();
	}

	void Reset()
	{
		PublishedPlayers.Reset();
		PendingMutations.Reset();
		NextDirtyOrdinal = 0;
	}

	uint64 NextSequence()
	{
		return ++Sequence;
	}

	int32 NumPending() const
	{
		return PendingMutations.Num();
	}

	const TMap<uint64, FRepStatsPlayerPingState>& GetPublishedPlayers() const
	{
		return PublishedPlayers;
	}

private:
	struct FPendingMutation
	{
		FRepStatsPlayerPingState State;
		uint64 DirtyOrdinal = 0;
		bool bRemove = false;
	};

	FPendingMutation& FindOrAddMutation(const uint64 PlayerId)
	{
		if (FPendingMutation* Existing = PendingMutations.Find(PlayerId))
		{
			return *Existing;
		}

		FPendingMutation& Added = PendingMutations.Add(PlayerId);
		Added.DirtyOrdinal = ++NextDirtyOrdinal;
		return Added;
	}

	TMap<uint64, FRepStatsPlayerPingState> PublishedPlayers;
	TMap<uint64, FPendingMutation> PendingMutations;
	uint64 NextDirtyOrdinal = 0;
	uint64 Sequence = 0;
};
