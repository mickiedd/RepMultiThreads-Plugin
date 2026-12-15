// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Interfaces/IPv4/IPv4Address.h"

namespace TsRepRouterQueuePolicy
{
	static constexpr int32 UniversalQueueDefaultMaxMessages = 32768;
	static constexpr int64 UniversalQueueDefaultMaxPayloadBytes = 64ll * 1024ll * 1024ll;
	// Bounds the time a producer holds router admission/state locks while amortizing those locks
	// across the FIFO drain. This is an in-process ownership batch and does not change UDP framing.
	static constexpr int32 UniversalHandoffBatchMaxMessages = 64;
	static constexpr int32 ClientQueueDefaultMaxMessages = 32768;
	static constexpr int64 ClientQueueDefaultMaxPayloadBytes = 64ll * 1024ll * 1024ll;
	static constexpr int32 ClientDefaultHighPriorityReservedQueueMessages = 4096;
	static constexpr int64 ClientDefaultHighPriorityReservedQueuePayloadBytes = 4ll * 1024ll * 1024ll;
	static constexpr int32 ClientDefaultFifoDrainLimitPerPriority = 2048;
	static constexpr int32 ClientDefaultSendWorkLimit = 4096;
	static constexpr int32 ClientDefaultLowPriorityReservedBytes = 64 * 1024;
	static constexpr int32 ClientDefaultLowPriorityReservedWorkItems = 512;

	enum class EUniversalQueueAdmission : uint8
	{
		Accepted,
		MessageLimit,
		ByteLimit,
		Oversized,
	};

	// Non-positive queue limits disable that limit. MaxSinglePayloadBytes is a protocol limit and
	// remains mandatory when non-zero. Payload bytes match the deep-copied allocation owned by the
	// router queue; the separate message cap bounds per-item overhead.
	FORCEINLINE EUniversalQueueAdmission EvaluateUniversalQueueAdmission(
		const int32 PendingMessages,
		const int64 PendingPayloadBytes,
		const SIZE_T IncomingPayloadBytes,
		const int32 MaxMessages,
		const int64 MaxPayloadBytes,
		const SIZE_T MaxSinglePayloadBytes)
	{
		if ((MaxSinglePayloadBytes > 0 && IncomingPayloadBytes > MaxSinglePayloadBytes) ||
			IncomingPayloadBytes > static_cast<SIZE_T>(MAX_int64))
		{
			return EUniversalQueueAdmission::Oversized;
		}
		if (MaxMessages > 0 && FMath::Max(PendingMessages, 0) >= MaxMessages)
		{
			return EUniversalQueueAdmission::MessageLimit;
		}

		const int64 SafePendingBytes = FMath::Max<int64>(PendingPayloadBytes, 0);
		const int64 IncomingBytes = static_cast<int64>(IncomingPayloadBytes);
		if (SafePendingBytes > MAX_int64 - IncomingBytes ||
			(MaxPayloadBytes > 0 &&
				(IncomingBytes > MaxPayloadBytes || SafePendingBytes > MaxPayloadBytes - IncomingBytes)))
		{
			return EUniversalQueueAdmission::ByteLimit;
		}
		return EUniversalQueueAdmission::Accepted;
	}

	enum class EClientQueueAdmission : uint8
	{
		Accepted,
		MessageLimit,
		ByteLimit,
		HighPriorityMessageReservation,
		HighPriorityByteReservation,
		InvalidPayload,
	};

	enum class EClientByteBudgetDecision : uint8
	{
		Allowed,
		GlobalLimit,
		PassLimit,
	};

	enum class EDatagramSendOutcome : uint8
	{
		Complete,
		Partial,
		Failed,
	};

	// UDP callers have different ownership policies after a partial send, but they must agree on
	// what the socket result means. Keeping this decision pure lets direct FSocket calls avoid the
	// out-of-line TsRep wrapper without changing retry or dequeue behavior.
	FORCEINLINE EDatagramSendOutcome ClassifyDatagramSendOutcome(
		const bool bSendCallSucceeded,
		const int32 BytesSent,
		const SIZE_T RequestedBytes)
	{
		if (!bSendCallSucceeded)
		{
			return EDatagramSendOutcome::Failed;
		}
		return BytesSent >= 0 && static_cast<SIZE_T>(BytesSent) == RequestedBytes
			? EDatagramSendOutcome::Complete
			: EDatagramSendOutcome::Partial;
	}

	// Client datagrams use an exclusive send-buffer limit: a payload whose size equals the
	// configured buffer size was rejected by the existing sender and cannot ever make progress.
	FORCEINLINE EClientQueueAdmission EvaluateClientQueueAdmission(
		const int32 PendingMessages,
		const int64 PendingPayloadBytes,
		const SIZE_T IncomingPayloadBytes,
		const int32 MaxMessages,
		const int64 MaxPayloadBytes,
		const int32 SendBufferSizeExclusive)
	{
		if (IncomingPayloadBytes == 0 ||
			SendBufferSizeExclusive <= 0 ||
			IncomingPayloadBytes >= static_cast<SIZE_T>(SendBufferSizeExclusive) ||
			IncomingPayloadBytes > static_cast<SIZE_T>(MAX_int64))
		{
			return EClientQueueAdmission::InvalidPayload;
		}
		if (MaxMessages > 0 && FMath::Max(PendingMessages, 0) >= MaxMessages)
		{
			return EClientQueueAdmission::MessageLimit;
		}

		const int64 SafePendingBytes = FMath::Max<int64>(PendingPayloadBytes, 0);
		const int64 IncomingBytes = static_cast<int64>(IncomingPayloadBytes);
		if (SafePendingBytes > MAX_int64 - IncomingBytes ||
			(MaxPayloadBytes > 0 &&
				(IncomingBytes > MaxPayloadBytes || SafePendingBytes > MaxPayloadBytes - IncomingBytes)))
		{
			return EClientQueueAdmission::ByteLimit;
		}
		return EClientQueueAdmission::Accepted;
	}

	// Low-priority traffic cannot consume the final reserved slice of an enabled aggregate cap.
	// High-priority traffic still uses the full cap, so a low flood cannot force newer high-priority
	// datagrams to be tail-dropped before they reach the priority scheduler.
	FORCEINLINE EClientQueueAdmission EvaluatePriorityClientQueueAdmission(
		const int32 PendingMessages,
		const int64 PendingPayloadBytes,
		const SIZE_T IncomingPayloadBytes,
		const int32 MaxMessages,
		const int64 MaxPayloadBytes,
		const int32 SendBufferSizeExclusive,
		const bool bHighPriority,
		const int32 HighPriorityReservedMessages,
		const int64 HighPriorityReservedPayloadBytes)
	{
		const EClientQueueAdmission FullCapAdmission = EvaluateClientQueueAdmission(
			PendingMessages,
			PendingPayloadBytes,
			IncomingPayloadBytes,
			MaxMessages,
			MaxPayloadBytes,
			SendBufferSizeExclusive);
		if (FullCapAdmission != EClientQueueAdmission::Accepted || bHighPriority)
		{
			return FullCapAdmission;
		}

		if (MaxMessages > 0 && HighPriorityReservedMessages > 0)
		{
			const int32 LowPriorityMessageLimit =
				MaxMessages - FMath::Min(MaxMessages, HighPriorityReservedMessages);
			if (FMath::Max(PendingMessages, 0) >= LowPriorityMessageLimit)
			{
				return EClientQueueAdmission::HighPriorityMessageReservation;
			}
		}

		if (MaxPayloadBytes > 0 && HighPriorityReservedPayloadBytes > 0)
		{
			const int64 LowPriorityPayloadLimit =
				MaxPayloadBytes - FMath::Min(MaxPayloadBytes, HighPriorityReservedPayloadBytes);
			const int64 SafePendingBytes = FMath::Max<int64>(PendingPayloadBytes, 0);
			const int64 IncomingBytes = static_cast<int64>(IncomingPayloadBytes);
			if (IncomingBytes > LowPriorityPayloadLimit ||
				SafePendingBytes > LowPriorityPayloadLimit - IncomingBytes)
			{
				return EClientQueueAdmission::HighPriorityByteReservation;
			}
		}

		return EClientQueueAdmission::Accepted;
	}

	FORCEINLINE SIZE_T CalculateHighPriorityByteBudget(
		const SIZE_T TotalByteBudget,
		const SIZE_T LowPriorityReservedBytes,
		const bool bHasLowPriorityBacklog,
		const SIZE_T MinimumHighPriorityBudget)
	{
		if (!bHasLowPriorityBacklog)
		{
			return TotalByteBudget;
		}

		const SIZE_T UnreservedBudget =
			TotalByteBudget - FMath::Min(TotalByteBudget, LowPriorityReservedBytes);
		return FMath::Max(
			UnreservedBudget,
			FMath::Min(TotalByteBudget, MinimumHighPriorityBudget));
	}

	FORCEINLINE int32 CalculateHighPriorityWorkBudget(
		const int32 TotalWorkBudget,
		const int32 LowPriorityReservedWorkItems,
		const bool bHasLowPriorityBacklog,
		const int32 MinimumHighPriorityBudget)
	{
		const int32 SafeTotalWorkBudget = FMath::Max(TotalWorkBudget, 0);
		if (!bHasLowPriorityBacklog)
		{
			return SafeTotalWorkBudget;
		}

		const int32 SafeReservedWorkItems = FMath::Max(LowPriorityReservedWorkItems, 0);
		const int32 UnreservedBudget =
			SafeTotalWorkBudget - FMath::Min(SafeTotalWorkBudget, SafeReservedWorkItems);
		return FMath::Max(
			UnreservedBudget,
			FMath::Min(SafeTotalWorkBudget, FMath::Max(MinimumHighPriorityBudget, 0)));
	}

	FORCEINLINE EClientByteBudgetDecision EvaluateClientByteBudget(
		const SIZE_T MessageBytes,
		const SIZE_T BytesSentThisPass,
		const SIZE_T MaxBytesThisPass,
		const SIZE_T GlobalBytesRemaining)
	{
		// Global is checked first because the low/reclaim pass slice equals the global allowance.
		// This keeps a global exhaustion distinguishable from a high-priority reservation exit.
		if (MessageBytes > GlobalBytesRemaining)
		{
			return EClientByteBudgetDecision::GlobalLimit;
		}

		const SIZE_T PassBytesRemaining =
			MaxBytesThisPass - FMath::Min(BytesSentThisPass, MaxBytesThisPass);
		return MessageBytes > PassBytesRemaining
			? EClientByteBudgetDecision::PassLimit
			: EClientByteBudgetDecision::Allowed;
	}

	// A player id always decodes to a syntactically valid IPv4 string, so parsing alone cannot
	// validate a destination. Client traffic must target a non-zero unicast address and port.
	FORCEINLINE bool IsValidClientEndpoint(const FIPv4Address& Address, const uint16 Port)
	{
		return Port != 0 &&
			Address != FIPv4Address::Any &&
			Address != FIPv4Address::LanBroadcast &&
			!Address.IsMulticastAddress();
	}

	// Failed records were removed from the consumer's head in Batch order. Put them back ahead of
	// any item already deferred so retry never lets a newer record overtake an older one.
	template <typename ElementType, typename DeferredAllocator, typename BatchAllocator>
	FORCEINLINE void PrependRetryBatch(
		TArray<ElementType, DeferredAllocator>& Deferred,
		const TArray<ElementType, BatchAllocator>& Batch)
	{
		if (!Batch.IsEmpty())
		{
			Deferred.Insert(Batch.GetData(), Batch.Num(), 0);
		}
	}
}
