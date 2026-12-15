// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepIPv6Diagnostics.h"
#include "TsRepEndpoint.h"
#include "TsRepRouterProtocol.h"
#include "HAL/IConsoleManager.h"
#include <atomic>

DEFINE_LOG_CATEGORY_STATIC(LogTsRepIPv6Diagnostics, Log, All);

namespace TsRepIPv6Diagnostics
{
namespace
{
    std::atomic<uint64> Totals[EventCount]{};
    std::atomic<uint64> NextLogCycles[EventCount]{};
    const TCHAR* Names[EventCount] = {
        TEXT("primary_ipv4"), TEXT("primary_ipv6"), TEXT("secondary_ipv4"), TEXT("secondary_ipv6"),
        TEXT("unsupported_family"), TEXT("endpoint_lookup_miss"), TEXT("stale_generation_reject"), TEXT("stale_route_commit_reject"),
        TEXT("ipv6_socket_create_failure"), TEXT("ipv6_socket_bind_failure"), TEXT("ipv6_heartbeat_loss"),
        TEXT("router_registration_accepted"), TEXT("router_registration_rejected"), TEXT("router_ready"),
        TEXT("router_readiness_failure"), TEXT("startup_rollback"), TEXT("partial_socket_rollback")
    };

    FAutoConsoleCommand DumpCommand(TEXT("tsrep.IPv6Diagnostics"),
        TEXT("Print bounded IPv6 rollout diagnostics as JSON. Values are process-lifetime event totals, not active gauges."),
        FConsoleCommandDelegate::CreateLambda([]()
        {
            UE_LOG(LogTsRepIPv6Diagnostics, Display, TEXT("%s"), *Snapshot().ToJson());
        }));
}

const TCHAR* EventName(const EEvent Event)
{
    const int32 Index = static_cast<int32>(Event);
    return Index >= 0 && Index < EventCount ? Names[Index] : TEXT("invalid_event");
}

void Record(const EEvent Event, const TCHAR* Context)
{
    const int32 Index = static_cast<int32>(Event);
    if (Index < 0 || Index >= EventCount) return;
    const uint64 Total = Totals[Index].fetch_add(1, std::memory_order_relaxed) + 1;
    const uint64 Now = FPlatformTime::Cycles64();
    uint64 Next = NextLogCycles[Index].load(std::memory_order_relaxed);
    if (Now >= Next && NextLogCycles[Index].compare_exchange_strong(Next,
        Now + static_cast<uint64>(5.0 / FPlatformTime::GetSecondsPerCycle64()), std::memory_order_relaxed))
    {
        UE_LOG(LogTsRepIPv6Diagnostics, Log, TEXT("event=%s total=%llu semantics=process_lifetime_events context=%s"),
            EventName(Event), Total, Context ? Context : TEXT("none"));
    }
}

void RecordPrimarySession(const FTsRepEndpointKey& Endpoint)
{
    if (!Endpoint.IsValid(true)) { Record(EEvent::UnsupportedFamily, TEXT("primary_session")); return; }
    Record(Endpoint.IsIPv6() ? EEvent::PrimaryIPv6 : EEvent::PrimaryIPv4, TEXT("primary_session"));
}

void RecordSecondaryRoute(const FTsRepEndpointKey& Endpoint)
{
    if (!Endpoint.IsValid(true)) { Record(EEvent::UnsupportedFamily, TEXT("secondary_route")); return; }
    Record(Endpoint.IsIPv6() ? EEvent::SecondaryIPv6 : EEvent::SecondaryIPv4, TEXT("route_commit"));
}

void RecordHeartbeatRecovery(const FTsRepEndpointKey& Endpoint, uint64 ActiveWireSession, int32 PreviousRetries)
{
    if (Endpoint.IsIPv6() && Endpoint.IsValid(true) && ActiveWireSession != 0 && PreviousRetries == 0)
        Record(EEvent::IPv6HeartbeatLoss, TEXT("established_route_recovery"));
}

FSnapshot Snapshot()
{
    FSnapshot Result;
    for (int32 Index = 0; Index < EventCount; ++Index)
        Result.Events[Index] = Totals[Index].load(std::memory_order_relaxed);
    return Result;
}

uint64 FSnapshot::Get(const EEvent Event) const
{
    const int32 Index = static_cast<int32>(Event);
    return Index >= 0 && Index < EventCount ? Events[Index] : 0;
}

FString FSnapshot::ToJson() const
{
    FString Result = FString::Printf(TEXT("{\"semantics\":\"process_lifetime_events\",\"router_revision\":%u,\"envelope_version\":%u,\"family_policy\":%u,\"internal_datagram_limit\":%u"),
        TsRepRouterProtocol::Revision, TsRepRouterProtocol::EnvelopeVersion,
        TsRepRouterProtocol::DualStackPolicy, TsRepRouterProtocol::MaxInternalDatagram);
    for (int32 Index = 0; Index < EventCount; ++Index)
        Result += FString::Printf(TEXT(",\"%s\":%llu"), Names[Index], Events[Index]);
    return Result + TEXT("}");
}
}
