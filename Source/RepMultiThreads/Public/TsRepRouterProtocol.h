// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "TsRepArchive.h"
#include "TsRepEndpoint.h"
#include "TsRepIPv6Diagnostics.h"

namespace TsRepRouterProtocol
{
    inline constexpr uint32 Magic = 0x33524D54; // TMR3; distinct from legacy kind-only framing.
    inline constexpr uint16 Revision = 1;
    inline constexpr uint8 EnvelopeVersion = 1;
    inline constexpr uint8 DualStackPolicy = 3;
    inline constexpr uint32 MaxInternalDatagram = 65507;
    inline constexpr uint32 MaxPublicDatagram = 1232; // IPv6 minimum MTU 1280 - IPv6 40 - UDP 8.
    inline constexpr SIZE_T CapabilityBytes = 4 + 2 + 1 + 1 + 1 + 4 + 16;
    inline constexpr SIZE_T EndpointBytes = 1 + 2 + 4 + 16;
    // Every frame identifies the selected envelope and the particular Lord boot. A cached
    // readiness lease for a predecessor must never authorize data on its replacement.
    inline constexpr SIZE_T EnvelopeSelectionBytes = sizeof(uint8) + 16;
    inline constexpr SIZE_T SlavePrefixBytes = sizeof(ERouterMsgType) + 2 * sizeof(uint16) +
        CapabilityBytes + EnvelopeSelectionBytes;
    inline constexpr SIZE_T ForwardEndpointEnvelopeBytes = CapabilityBytes + EnvelopeSelectionBytes + EndpointBytes;
    inline constexpr SIZE_T LordUniversalPrefixBytes = ForwardEndpointEnvelopeBytes + sizeof(ERouterMsgType) + sizeof(uint16);
    // Universal travel is relayed once more by the Lord. Reserve the larger hop's envelope.
    inline constexpr SIZE_T MaxUniversalRecordBytes = MaxInternalDatagram - LordUniversalPrefixBytes;
    static_assert(LordUniversalPrefixBytes >= SlavePrefixBytes);
    static_assert(ForwardEndpointEnvelopeBytes + MaxPublicDatagram <= MaxInternalDatagram);
    inline constexpr double RegistrationLeaseSeconds = 2.0;
    inline constexpr int32 MaxRoutesPerSlave = 65536;

    // Keep retired process identities after their liveness entry disappears. Otherwise a
    // delayed registration can resurrect a predecessor once the successor lease expires.
    // Fail closed at the bound rather than evicting a tombstone and re-authorizing old work.
    struct FDSBootRegistry
    {
        static constexpr int32 MaxRetiredBoots = 4096;
        TMap<uint16,FGuid> CurrentBoots;
        TSet<FGuid> RetiredBoots;

        bool TryRegister(uint16 DSPort, const FGuid& Instance, bool bCurrentLeaseAlive)
        {
            if (!DSPort || !Instance.IsValid() || RetiredBoots.Contains(Instance)) return false;
            if (const FGuid* Current = CurrentBoots.Find(DSPort))
            {
                if (*Current == Instance) return true;
                if (bCurrentLeaseAlive || RetiredBoots.Num() >= MaxRetiredBoots) return false;
                RetiredBoots.Add(*Current);
            }
            CurrentBoots.Add(DSPort,Instance);
            return true;
        }
    };

    struct FRegistrationState
    {
        FGuid LordInstance;
        TSet<FGuid> RetiredLordInstances;
        uint64 RequestedSequence = 0;
        uint64 AcceptedSequence = 0;
        double LastAckSeconds = 0;

        uint64 BeginRequest() { return ++RequestedSequence; }
        bool IsReady(double Now) const
        {
            return LordInstance.IsValid() && AcceptedSequence != 0 &&
                Now >= LastAckSeconds && Now - LastAckSeconds < RegistrationLeaseSeconds;
        }
        bool AcceptAck(const FGuid& ExpectedDS, const FGuid& TargetDS, const FGuid& Lord,
            uint64 Sequence, double Now)
        {
            if (ExpectedDS != TargetDS || !Lord.IsValid() || RetiredLordInstances.Contains(Lord) || Sequence == 0 ||
                Sequence > RequestedSequence || Sequence <= AcceptedSequence)
            {
                TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterRegistrationRejected, TEXT("registration_ack"));
                return false;
            }
            const bool bReadyTransition = !IsReady(Now) || Lord != LordInstance;
            if (Lord != LordInstance && LordInstance.IsValid())
            {
                if (RetiredLordInstances.Num() >= FDSBootRegistry::MaxRetiredBoots)
                {
                    TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterRegistrationRejected, TEXT("retired_lord_capacity"));
                    return false;
                }
                RetiredLordInstances.Add(LordInstance);
            }
            LordInstance = Lord;
            AcceptedSequence = Sequence;
            LastAckSeconds = Now;
            if (bReadyTransition) TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterReady, TEXT("registration_ack"));
            return true;
        }
        bool AcceptData(const FGuid& ExpectedDS, const FGuid& TargetDS, const FGuid& Lord, double Now) const
        {
            const bool bAccepted = ExpectedDS == TargetDS && Lord == LordInstance && IsReady(Now);
            if (!bAccepted) TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterReadinessFailure, TEXT("lord_envelope"));
            return bAccepted;
        }
    };

    inline void WriteCapabilities(FTsRepWriter& W, const FGuid& Instance)
    {
        W << Magic << Revision << EnvelopeVersion << EnvelopeVersion << DualStackPolicy
          << MaxInternalDatagram << Instance;
    }
    inline bool ReadCapabilities(FTsRepReader& R, FGuid& Instance)
    {
        Instance = {};
        if (R.GetSizeLeft() < CapabilityBytes) return false;
        uint32 M=0, MaxBytes=0; uint16 Rev=0; uint8 Min=0, Max=0, Families=0;
        R << M << Rev << Min << Max << Families << MaxBytes << Instance;
        return !R.HasReadError() && M==Magic && Rev==Revision && Min<=EnvelopeVersion &&
            Max>=EnvelopeVersion && Min<=Max && Families==DualStackPolicy &&
            MaxBytes==MaxInternalDatagram && Instance.IsValid();
    }
    inline void WriteEnvelopeSelection(FTsRepWriter& W, const FGuid& LordInstance)
    {
        W << EnvelopeVersion << LordInstance;
    }
    inline bool ReadEnvelopeSelection(FTsRepReader& R, FGuid& LordInstance)
    {
        LordInstance = {};
        if (R.GetSizeLeft() < EnvelopeSelectionBytes) return false;
        uint8 Selected = 0;
        R << Selected << LordInstance;
        return !R.HasReadError() && Selected == EnvelopeVersion;
    }
    inline void WriteSlaveHeader(FTsRepWriter& W, ERouterMsgType Kind, uint16 DSPort,
        uint16 SlavePort, const FGuid& DSInstance, const FGuid& LordInstance)
    {
        W << Kind << DSPort << SlavePort;
        WriteCapabilities(W,DSInstance);
        WriteEnvelopeSelection(W,LordInstance);
    }
    inline void WriteEndpoint(FTsRepWriter& W, const FTsRepEndpointKey& E)
    {
        W << E.Family << E.Port << E.ScopeId;
        for (uint8 B : E.Address) W << B;
    }
    inline bool ReadEndpoint(FTsRepReader& R, FTsRepEndpointKey& E, bool AllowEmpty=false)
    {
        E = {};
        if (R.GetSizeLeft() < EndpointBytes) return false;
        R << E.Family << E.Port << E.ScopeId;
        for (uint8& B : E.Address) R << B;
        return !R.HasReadError() && ((AllowEmpty && E==FTsRepEndpointKey()) || E.IsValid(true));
    }
}

// Full immutable destination and identity. Never key a shared Lord by DS-local PlayerId alone.
struct FTsRepRouterRoute
{
    uint16 DSPort=0;
    FGuid DSInstance;
    uint64 PlayerId=0, PrimarySessionToken=0, EndpointGeneration=0, WireSessionId=0;
    FTsRepEndpointKey Endpoint;
    bool IsValid() const { return DSPort && DSInstance.IsValid() && PlayerId && PrimarySessionToken &&
        EndpointGeneration && WireSessionId && Endpoint.IsValid(true); }
    bool operator==(const FTsRepRouterRoute& B) const
    {
        return DSPort==B.DSPort && DSInstance==B.DSInstance && PlayerId==B.PlayerId &&
            PrimarySessionToken==B.PrimarySessionToken && EndpointGeneration==B.EndpointGeneration &&
            WireSessionId==B.WireSessionId && Endpoint==B.Endpoint;
    }
};
inline uint32 GetTypeHash(const FTsRepRouterRoute& R)
{
    uint32 H=HashCombine(GetTypeHash(R.DSPort),GetTypeHash(R.DSInstance));
    H=HashCombine(H,GetTypeHash(R.PlayerId)); H=HashCombine(H,GetTypeHash(R.PrimarySessionToken));
    H=HashCombine(H,GetTypeHash(R.EndpointGeneration)); H=HashCombine(H,GetTypeHash(R.WireSessionId));
    return HashCombine(H,GetTypeHash(R.Endpoint));
}
namespace TsRepRouterProtocol
{
    inline constexpr SIZE_T RouteBytes = 2 + 16 + 4*8 + EndpointBytes;
    inline void WriteRoute(FTsRepWriter& W, const FTsRepRouterRoute& R)
    {
        W << R.DSPort << R.DSInstance << R.PlayerId << R.PrimarySessionToken << R.EndpointGeneration << R.WireSessionId;
        WriteEndpoint(W,R.Endpoint);
    }
    inline bool ReadRoute(FTsRepReader& R, FTsRepRouterRoute& Route)
    {
        Route={};
        if (R.GetSizeLeft()<RouteBytes) return false;
        R << Route.DSPort << Route.DSInstance << Route.PlayerId << Route.PrimarySessionToken
          << Route.EndpointGeneration << Route.WireSessionId;
        return ReadEndpoint(R,Route.Endpoint) && Route.IsValid();
    }
    // Monotonic replacement within one DS boot. An equal tuple cannot change its endpoint/session.
    inline bool CanReplace(const FTsRepRouterRoute& Old, const FTsRepRouterRoute& Next)
    {
        return Next.IsValid() && Old.DSPort==Next.DSPort && Old.DSInstance==Next.DSInstance &&
            Old.PlayerId==Next.PlayerId && (Next.PrimarySessionToken>Old.PrimarySessionToken ||
            (Next.PrimarySessionToken==Old.PrimarySessionToken &&
             (Next.EndpointGeneration>Old.EndpointGeneration || Next==Old)));
    }
}
