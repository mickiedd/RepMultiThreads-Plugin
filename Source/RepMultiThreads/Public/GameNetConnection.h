// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "IpConnection.h"
#include "TsRep.h"
#include "GameNetConnection.generated.h"

UCLASS(BlueprintType, Blueprintable)
class REPMULTITHREADS_API UGameNetConnection : public UIpConnection
{
	GENERATED_BODY()

public:
	UGameNetConnection(const FObjectInitializer& ObjectInitializer);

	virtual void InitBase(UNetDriver* InDriver, FSocket* InSocket, const FURL& InURL, EConnectionState InState, int32 InMaxPacket, int32 InPacketOverhead) override;
	virtual void InitRemoteConnection(UNetDriver* InDriver, FSocket* InSocket, const FURL& InURL, const FInternetAddr& InRemoteAddr, EConnectionState InState, int32 InMaxPacket, int32 InPacketOverhead) override;
	virtual void InitLocalConnection(UNetDriver* InDriver, FSocket* InSocket, const FURL& InURL, EConnectionState InState, int32 InMaxPacket, int32 InPacketOverhead) override;
	virtual void LowLevelSend(void* Data, int32 CountBits, FOutPacketTraits& Traits) override;
	virtual void ReceivedRawPacket(void* Data, int32 Count) override;
	virtual void ReceivedPacket(FBitReader& Reader, bool bIsReinjectedPacket = false, bool bDispatchPacket = true) override;
	virtual void FlushNet(bool bIgnoreSimulation = false) override;
	virtual void CleanUp() override;
	/**
	 * Records the first game-level cause that starts this connection's teardown. Callers explicitly
	 * classify normal/requested exits as expected and detected faults as failures. Transport failures
	 * can bypass gameplay code entirely, so CleanUp also emits a snapshot when no cause was recorded.
	 * The first cause wins and therefore remains the root initiator.
	 */
	void RecordDisconnectIntent(const FString& InReason, const TCHAR* InSource, bool bInExpected);
	const FString& GetDisconnectIntentReason() const { return DisconnectIntentReason; }
	const FString& GetDisconnectIntentSource() const { return DisconnectIntentSource; }
	bool IsDisconnectIntentExpected() const { return !DisconnectIntentReason.IsEmpty() && bDisconnectIntentExpected; }
	/**
	 * Stores a client-provided disconnect report separately from authoritative local causes. The
	 * report is only considered a confirmed normal exit when the connection also receives Unreal's
	 * close-reason control message within a short correlation window.
	 */
	void RecordRemoteDisconnectIntent(const FString& InReason, const TCHAR* InSource);
	const FString& GetRemoteDisconnectIntentReason() const { return RemoteDisconnectIntentReason; }
	const FString& GetRemoteDisconnectIntentSource() const { return RemoteDisconnectIntentSource; }
	double GetRemoteDisconnectIntentAgeSeconds() const;
	bool IsRemoteDisconnectIntentConfirmed() const;
	FString ToString();
	uint64 LocalPlayerId = 0;
	// Monotonic process-local identity for this primary UNetConnection instance. Delayed cleanup
	// carries both this token and the opaque player ID so an old connection cannot retire a successor.
	uint64 TsRepPrimarySessionToken = 0;
	bool bIdlePrimaryAck = false;
	// Per-primary credential delivered only over this UNetConnection's remote endpoint. The public
	// secondary socket must echo it in Msg_Port before it can touch endpoint-admission state.
	FGuid TsRepEndpointBootstrapSecret;
	uint16 TsRepAdvertisedRouterPort = 9527;
	FURL CachedURL;
	// Captured by InitLocalConnection even when DNS resolution defers secondary startup.
	// Never read the shared rep-thread cache to identify this primary's destination DS.
	uint16 GetTsRepPrimaryDSPort() const;

	// One-shot guard so the game-thread -> rep-thread disconnect dispatch (C_GameThreadDisconnectClient
	// pushed from CleanUp) only fires once even if CleanUp runs multiple times for the same connection.
	bool bRepDisconnectDispatched = false;

	bool SendValidPortToClient(uint16 InPort, uint64 InRequestNonce,
		const FGuid& InChallenge);
	void SendLocalPlayerIdToClient();
	void SendCriticalErrorToClient();

	/** Last successful LocalPlayerId datagram send time, used independently of normal replication traffic. */
	double LastLocalPlayerIdSendTimeSeconds = 0.0;

	/** Accumulated data size in bytes while LocalPlayerId is 0 (client side only) */
	int64 AccumulatedDataWhilePlayerIdZero = 0;

private:
	friend class UGameNetDriver;
	void SyncActorRelevancy();
	uint64 ReplicatedRouteGeneration = 0;
	// The actor's ID remains available when its weak key expires during channel cleanup.
	TMap<TWeakObjectPtr<AActor>, uint32> ReplicatedActors;
	FString DisconnectIntentReason;
	FString DisconnectIntentSource;
	double DisconnectIntentTimeSeconds = 0.0;
	bool bDisconnectIntentExpected = false;
	FString RemoteDisconnectIntentReason;
	FString RemoteDisconnectIntentSource;
	double RemoteDisconnectIntentTimeSeconds = 0.0;
	bool bDisconnectCleanupLogged = false;
};
