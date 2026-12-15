// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

// One terminal outcome of the authoritative visit, not a second relevancy authority.
enum class ETsRepRelevancyOutcome : uint8
{
	BlockedAll,
	ReplayRelevant,
	EstablishedRelevant,
	ParentInheritedRelevant,
	OwnerOnlyReject,
	DistanceDisabledReject,
	MissingPlayerLocationReject,
	MissingObjectLocationReject,
	OutsideCullReject,
	DistanceRelevant,
	Count
};

struct FTsRepRelevancyDiagnostic
{
	ETsRepRelevancyOutcome Outcome = ETsRepRelevancyOutcome::OutsideCullReject;
	bool bHasValidOuter = false;
	bool bParentResolved = false;
	bool bParentLocationFallback = false;
};

namespace TsRepArchive3Relevancy
{
	// No distance or persistent state prediction. In particular, a valid but unresolved outer
	// is NOT a root. Caller supplies the existing full direct-relevancy predicate and the same
	// explicit player-location presence snapshot that the authoritative visit will use.
	inline ETsRepRelevancyOutcome PredictRootReject(bool bReplay, bool bDirectlyRelevant,
		bool bHasValidOuter, bool bOnlyRelevantToOwner, bool bHasPlayerLocation)
	{
		if (bReplay || bDirectlyRelevant || bHasValidOuter) return ETsRepRelevancyOutcome::Count;
		if (bOnlyRelevantToOwner) return ETsRepRelevancyOutcome::OwnerOnlyReject;
		return bHasPlayerLocation ? ETsRepRelevancyOutcome::Count : ETsRepRelevancyOutcome::MissingPlayerLocationReject;
	}

	inline bool IsRelevant(ETsRepRelevancyOutcome Outcome)
	{
		return Outcome == ETsRepRelevancyOutcome::ReplayRelevant ||
			Outcome == ETsRepRelevancyOutcome::EstablishedRelevant ||
			Outcome == ETsRepRelevancyOutcome::ParentInheritedRelevant ||
			Outcome == ETsRepRelevancyOutcome::DistanceRelevant;
	}

	// Enforcement is deliberately unavailable until independent live shadow/churn gates pass.
	// Unsupported modes fail off, not into an unvalidated behavioral mode.
	inline bool IsShadowMode(int32 Mode) { return Mode == 1; }
}

// Worker-owned scratch; no archive/UObject/GUID-map pointers, no state across players or ticks.
// Capacity stays bounded even if the gathered set grows. Overflow affects coverage, never output.
struct FTsRepArchive3Shadow
{
	static constexpr int32 MaxPredictions = 4096;
	TMap<uint32, ETsRepRelevancyOutcome> Predictions;
	int32 Predicted = 0;
	int32 ActualReject = 0;
	int32 ActualRelevant = 0;
	int32 ActualNewlyRelevant = 0;
	int32 ReasonChanged = 0;
	int32 NoAuthoritativeDecision = 0;
	int32 StorageOverflow = 0;

	void FinishPlayer()
	{
		NoAuthoritativeDecision += Predictions.Num();
		Predictions.Reset();
	}
	void BeginTick()
	{
		Predictions.Reset();
		Predicted = ActualReject = ActualRelevant = ActualNewlyRelevant = ReasonChanged = 0;
		NoAuthoritativeDecision = StorageOverflow = 0;
	}
	void Predict(uint32 ObjectId, ETsRepRelevancyOutcome Reason)
	{
		if (Reason == ETsRepRelevancyOutcome::Count) return;
		++Predicted;
		if (Predictions.Num() >= MaxPredictions) { ++StorageOverflow; return; }
		Predictions.Add(ObjectId, Reason);
	}
	void Observe(uint32 ObjectId, ETsRepRelevancyOutcome Actual, bool bNewlyRelevant)
	{
		ETsRepRelevancyOutcome PredictedReason;
		if (!Predictions.RemoveAndCopyValue(ObjectId, PredictedReason)) return;
		if (Actual == ETsRepRelevancyOutcome::Count) { ++NoAuthoritativeDecision; return; }
		if (TsRepArchive3Relevancy::IsRelevant(Actual)) ++ActualRelevant; else ++ActualReject;
		if (bNewlyRelevant) ++ActualNewlyRelevant;
		if (PredictedReason != Actual) ++ReasonChanged;
	}
	bool IsClosed() const
	{
		return Predictions.Num() == 0 &&
			Predicted == ActualReject + ActualRelevant + NoAuthoritativeDecision + StorageOverflow;
	}
};
