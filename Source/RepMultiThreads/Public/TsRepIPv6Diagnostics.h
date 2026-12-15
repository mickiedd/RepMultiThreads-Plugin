// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

struct FTsRepEndpointKey;

namespace TsRepIPv6Diagnostics
{
    // Monotonic process-lifetime event totals, never active-session gauges. Route commits
    // include authenticated replacements; retries which do not commit do not add a route.
    enum class EEvent : uint8
    {
        PrimaryIPv4, PrimaryIPv6, SecondaryIPv4, SecondaryIPv6,
        UnsupportedFamily, EndpointLookupMiss, StaleGenerationReject, StaleRouteCommitReject,
        IPv6SocketCreateFailure, IPv6SocketBindFailure, IPv6HeartbeatLoss,
        RouterRegistrationAccepted, RouterRegistrationRejected, RouterReady,
        RouterReadinessFailure, StartupRollback, PartialSocketRollback,
        Count
    };
    inline constexpr int32 EventCount = static_cast<int32>(EEvent::Count);

    struct REPMULTITHREADS_API FSnapshot
    {
        uint64 Events[EventCount] = {};
        uint64 Get(EEvent Event) const;
        FString ToJson() const;
    };

    // O(1), fixed storage, thread safe. Logs at most once per event per five seconds.
    // Context must be a static operation/reason label; never pass credentials or packet bytes.
    REPMULTITHREADS_API void Record(EEvent Event, const TCHAR* Context = nullptr);
    REPMULTITHREADS_API void RecordPrimarySession(const FTsRepEndpointKey& Endpoint);
    REPMULTITHREADS_API void RecordSecondaryRoute(const FTsRepEndpointKey& Endpoint);
    // Called at the existing reconnect watchdog's recovery decision, once per lost
    // established route; retries, IPv4 routes and pre-admission startup are excluded.
    REPMULTITHREADS_API void RecordHeartbeatRecovery(const FTsRepEndpointKey& Endpoint, uint64 ActiveWireSession, int32 PreviousRetries);
    REPMULTITHREADS_API FSnapshot Snapshot();
    REPMULTITHREADS_API const TCHAR* EventName(EEvent Event);
}
