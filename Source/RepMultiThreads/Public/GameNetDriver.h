// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "IpNetDriver.h"
#include "TsRep.h"
#include "TsRepNotAckedKick.h"
#include "GameNetDriver.generated.h"

// Per driver. Wall time schedules native passes, while Unreal receives the
// simulation delta accumulated since the last pass. Never replay missed ticks.
struct FTsRepNativeCadence
{
	double NextPass = 0.0;
	double PendingDelta = 0.0;
	uint64 Passes = 0;

	bool Advance(double Now, float DeltaSeconds, float& PassDelta)
	{
		PendingDelta += DeltaSeconds;
		if (Passes && Now < NextPass) return false;
		NextPass = (!Passes || Now >= NextPass + 1.0) ? Now + 1.0 : NextPass + 1.0;
		PassDelta = static_cast<float>(PendingDelta);
		PendingDelta = 0.0;
		++Passes;
		return true;
	}
};

/** Uses stock IP actor channels to establish identity and relevancy for the worker transport. */
UCLASS(Transient)
class REPMULTITHREADS_API UGameNetDriver : public UIpNetDriver, public IGameNetDriverInterface
{
	GENERATED_BODY()

public:
	virtual bool InitBase(bool bInitAsClient, FNetworkNotify* InNotify, const FURL& URL, bool bReuseAddressAndPort, FString& Error) override;
	virtual void TickFlush(float DeltaSeconds) override;
	virtual int32 ServerReplicateActors(float DeltaSeconds) override;
	uint64 GetNativeReplicationPasses() const { return NativeCadence.Passes; }
	virtual void LowLevelDestroy() override;
	virtual void BeginDestroy() override;
	virtual UObject* GetObject(uint64 InNetGUIDValue) const override;

	bool RequiresPrimaryIPv6() const { return bRequireTsRepPrimaryIPv6; }
	int32 GetNetworkObjectsCount() const;
	int32 GetActiveObjectsCount() const;

	// Disconnect only the primary connection that originated the worker decision.
	bool CloseConnectionForPlayer(uint64 InPlayerUniqueId, uint64 ExpectedPrimarySessionToken, const FString& InReason);
	void ClearGaveUpNotAckedGuid(const FNetworkGUID& InGuid);
	bool HasGivenUpNotAcked(const FNetworkGUID& InNetGUID) const;
	struct FGaveUpNotAckedInfo
	{
		bool bPresent = false;
		int32 Count = 0;
		bool bLimitReached = false;
		double SecondsLocked = -1.0;
	};
	FGaveUpNotAckedInfo GetGiveUpNotAckedInfo(const FNetworkGUID& InNetGUID) const;

protected:
	virtual FUniqueSocket CreateAndBindSocket(TSharedRef<FInternetAddr> BindAddr, int32 Port,
		bool bReuseAddressAndPort, int32 DesiredRecvSize, int32 DesiredSendSize, FString& Error) override;
	virtual void OnLevelAddedToWorld(ULevel* Level, UWorld* InWorld) override;
	virtual void OnLevelRemovedFromWorld(ULevel* Level, UWorld* InWorld) override;

private:
#if WITH_DEV_AUTOMATION_TESTS
	friend class FTsRepPrimarySocketSmokeTest;
#endif
	void DetachWorkers();
	FTsRepNativeCadence NativeCadence;
	void SyncActorChannels();
	void TickReliable(ITsRepExecObject* InObj);
	FString PrimaryMultihomeAddress;
	bool bRequireTsRepPrimaryIPv6 = false;

	// Records ActorGUIDs the client has given up retrying (server never acked within the retry window).
	// Count = how many retry bursts have timed out for this GUID. Once Count reaches GObjNotAckedGaveUpLimit,
	// TickReliable stops rebuilding retry tasks for fully-synced objects — but the lock is time-bounded:
	// LockedSince stamps the moment Count first hit the limit, and after tsrep.ObjNotAckedGaveUpTimeoutSeconds
	// the entry expires so a transient stall (divided-packet reassembly, brief relevance gap, busy server
	// tick) gets another chance. Without the timeout the lock is self-reinforcing: we stop retrying -> the
	// object never acks -> the entry never clears. Cleared immediately when the object is observed acked
	// (TickReliable scan / condition-task success path). Timeout 0 = lock forever (legacy behavior).
	struct FGaveUpNotAckedEntry
	{
		int32 Count = 0;
		double LockedSince = 0.0; // FPlatformTime::Seconds() when Count first reached the give-up limit
	};
	TMap<FNetworkGUID, FGaveUpNotAckedEntry> GaveUpNotAckedGuids;

	// Incompatible-server kick watchdog (send direction). Tracks Msg_NetGUIDNotAck give-up events — each one
	// means a client reliable bunch went unacked for the full retry window. A give-up alone does NOT prove the
	// server is incompatible: on a busy server many actors go unacked for benign reasons (out of relevance,
	// destroyed server-side, a transient divided-packet reassembly stall), and — the case that actually bit
	// us — the retry tasks for every relevant actor are armed together during the post-travel spawn burst and
	// therefore expire together in one Task::Tick (~40ms). All the gating lives in
	// TsRepNotAckedKick::Evaluate: the local player's own actors must have been silent for longer than
	// GTsRepNotAckedKickStallSeconds (see LastNetGUIDAckTime), the actor must be within
	// GTsRepNotAckedKickMaxDistance, the client must not be mid-travel / async-loading, and at most one
	// give-up per GTsRepNotAckedKickSampleWindowSeconds counts, with the streak also having to span
	// GTsRepNotAckedKickMinStreakSeconds. The IsObjAcked success path in TickReliable refreshes
	// LastNetGUIDAckTime and resets the streak every frame on a live connection. Only a genuine sustained
	// inability to reach the server accumulates past GTsRepNotAckedKickThreshold and returns the player to
	// login instead of spinning the "gave up limit" storm forever. One-shot for the current Main runnable
	// lifecycle (bIncompatibleServerKickSent); connection recovery intentionally does not re-arm it.
	// Game-thread only — no synchronization (both the TickReliable scan and the Task::Tick timeout callbacks
	// that touch these run on the game thread via TickFlush).
	TsRepNotAckedKick::FState NotAckedKickState;
	// Game-thread clock (FPlatformTime::Seconds()) of the last ack observed on the local player's own actors
	// in the TickReliable scan. Drives the sustained-stall gate on the send-direction kick. 0 until the first
	// TickFlush on the client (lazy init) so a fresh connection gets a grace period equal to the stall window.
	double LastNetGUIDAckTime = 0.0;
	bool bIncompatibleServerKickSent = false;
};
