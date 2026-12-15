// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

namespace TsRepClientReceiveDrainPolicy {
// One TsRep datagram may contain many reliable bunches. Reading only one
// datagram per 10 ms rep-thread tick lets a short server burst fill the UDP
// receive queue and turns one dropped datagram into a large go-back-N resend.
// Keep the drain bounded so receive work cannot monopolize the rep thread,
// while allowing it to catch up after bursts.
static constexpr int32 DefaultPacketBudget = 64;
static constexpr int32 MaxPacketBudget = 4096;

// The default server heartbeat period is one second plus worker scheduling.
// An established route must survive that quiet interval even when all gameplay
// datagrams are lost. Keep initial admission/retry fast, but allow a missed
// heartbeat plus scheduling jitter before replacing the reliability session.
inline float ResolveReconnectInactivitySeconds(const float ConfiguredSeconds,
                                               const bool bEstablished) {
  const float RetrySeconds = FMath::IsFinite(ConfiguredSeconds) && ConfiguredSeconds > 0.0f
      ? ConfiguredSeconds : 1.0f;
  return bEstablished ? FMath::Max(RetrySeconds, 3.0f) : RetrySeconds;
}

struct FReceiveBatchRecoveryDecision {
  bool bShouldCommitRecovery = false;
  bool bForceHello = false;
  uint32 AcceptedSessionGeneration = 0;

  void NoteAcceptedReceive(const uint32 SessionGeneration) {
    if (bForceHello) {
      return;
    }
    bShouldCommitRecovery = true;
    AcceptedSessionGeneration = SessionGeneration;
  }

  void NoteWatermarkMismatch() {
    // Once the server rejects our watermark, preserve the forced Hello even if
    // another valid datagram was queued before or after the rejection.
    bForceHello = true;
    bShouldCommitRecovery = false;
    AcceptedSessionGeneration = 0;
  }
};

inline int32 ResolvePacketBudget(const int32 ConfiguredPacketBudget) {
  if (ConfiguredPacketBudget <= 0) {
    return DefaultPacketBudget;
  }

  return FMath::Min(ConfiguredPacketBudget, MaxPacketBudget);
}

template <typename TryReceiveType>
int32 DrainUntilEmptyOrBudget(const int32 ConfiguredPacketBudget,
                              TryReceiveType &&TryReceiveOne) {
  const int32 PacketBudget = ResolvePacketBudget(ConfiguredPacketBudget);
  int32 NumPacketsDrained = 0;
  while (NumPacketsDrained < PacketBudget && TryReceiveOne()) {
    ++NumPacketsDrained;
  }
  return NumPacketsDrained;
}
} // namespace TsRepClientReceiveDrainPolicy
