// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once
#include "CoreMinimal.h"
#include "HAL/ThreadSafeBool.h"
#include "Containers/Deque.h"
#include "TsRepThread.h"
#include "TsRepEndpoint.h"
#include "TsRepRouterProtocol.h"
#include "TsRepRouterLivenessPolicy.h"
#include "TsRepClientFlowControl.h"
#include "TsRepPortOwner.h"

// -TsRepRouterPort=<1..65535> overrides the default router port (9527).
// Resolve once per process so client, Slave and Lord always use the same transport port.
REPMULTITHREADS_API uint16 GetTsRepRouterPort();
REPMULTITHREADS_API bool TryParseTsRepRouterPort(const FString& Value, uint16& OutPort);
#define TS_REP_ROUTER_PORT GetTsRepRouterPort()

DECLARE_LOG_CATEGORY_EXTERN(LogTsRepRouter, Log, All);



struct FSlaveToLordPort
{
    uint16 DSPort;
    uint16 SlavePort;
    uint16 NumClients;
};

struct FMessageToClient
{
	FTsRepRouterRoute PlayerUniqueId;
    TArray<uint8> Data;
    double AddedTimeSeconds = 0;
    bool bRecovery = false;
};

struct FMessageCachedSendToClient
{
	explicit FMessageCachedSendToClient(TArray<uint8>&& InBufferData, double InAddedTime = 0, bool bInRecovery = false);
	TArray<uint8> Data;
	double LastSentTimeSeconds = 0.0;
    double AddedTimeSeconds = 0;
    bool bRecovery = false;
};

using FClientMessageQueue = TDeque<FMessageCachedSendToClient>;
using FClientMessageCache = TMap<FTsRepRouterRoute, FClientMessageQueue>;

struct FClientBandwidthTracker
{
    SIZE_T BytesSentThisTick = 0;
    uint64 LastResetTickId = MAX_uint64;
    double LastActivityTimeSeconds = 0.0;
    TSharedPtr<FInternetAddr> Address;
    TsRepClientFlowControl::FSendBudget SendBudget;

    void ResetForTick(const uint64 CurrentTickId)
    {
        if (LastResetTickId != CurrentTickId)
        {
            BytesSentThisTick = 0;
            LastResetTickId = CurrentTickId;
        }
    }

    bool CanSend(SIZE_T BytesToSend, int32 MaxBytesPerTick) const
    {
        return BytesSentThisTick + BytesToSend <= static_cast<SIZE_T>(MaxBytesPerTick);
    }

    void RecordSent(SIZE_T BytesSent)
    {
        BytesSentThisTick += BytesSent;
    }
};

struct FServerToSlaveLordStatus
{
    double ActiveTimeSeconds = 0.0f;
};

struct FLordSideSlaveInfo
{
    FLordSideSlaveInfo()
    {

    }
    void Init(const uint16 InDSPort, const uint16 InSlavePort);
    void Destroy();
    void TransferData(FSocket* InSenderSocket, const FTsRepEndpointKey& FromEndpoint, const void* InData, int32 InDataSize);
    void SendUniversalObjectSpecifyData(FSocket* InSenderSocket, const uint16 FromDSPort, const void* InData, const SIZE_T InDataSize) const;
    void SendSlaveDeadAlert(FSocket* InSenderSocket, uint16 InDeadDSPort) const;
    void SendUniversalTravelFailedAlert(FSocket* InSenderSocket, const uint16 PendingToDSPort, const void* InData, const SIZE_T InDataSize) const;
    void SendHeartbeat(FSocket* InSenderSocket, uint16 InNumClientsAccumulated) const;
    void Tick();
    bool IsSlaveAlive(double CurrentSeconds) const;
    uint16 DSPort = 0;
    uint16 SlavePort = 0;
    uint16 NumClients = 0;
    FGuid Instance;
    FGuid LordInstance;
    uint64 RegistrationSequence = 0;
    uint16 SourcePort=0;
    TMap<uint64, FTsRepRouterRoute> Routes;
    TsRepRouterLivenessPolicy::FSlaveLiveness Liveness;
    TSharedPtr<FInternetAddr> SlaveAddress;
    TArray<uint8> TransferBuffer;
};

class REPMULTITHREADS_API FTsRepRouterRunnable final : public FRunnable
{
public:
    virtual uint32 Run() override;
    virtual void Stop() override;
    virtual bool Init() override;

    bool IsValid() const { return SlaveSendingSocket != nullptr; }
    const FGuid& GetInstanceId() const { return InstanceId; }
    bool IsReady() const
    {
        FScopeLock Lock(&RegistrationMutex);
        return Registration.IsReady(FPlatformTime::Seconds());
    }
    bool AcceptLordEnvelope(const FGuid& Instance, const FGuid& LordInstance, bool bHeartbeat, uint64 Sequence = 0);
	FString GetReadinessFailureDetail(uint64* OutBindAttempts = nullptr) const;
    void ReportIncompatibleLordPacket();

    void LordInitRouterSocket();
    void SlaveInitRouterSocket(uint16 InDSPort, uint16 InTsRepPort, FTsRepRunnable* InMainWorker = nullptr);
    void WakeForClientSends() { RouterWake->Trigger(); }
    bool PopLocalClientPacket(TArray<uint8>& OutPacket);

    uint16 GetSlaveDSPort() const { return DSPort; }

    // Lock-free interface.
    // Run in Slave Router.
    void PushPortToLord(uint16 InDSPort, uint16 InSlavePort, uint16 InNumClients);
    // Always consumes InUniversalData. Accepted payloads remain owned by the router until sent or
    // drained; rejected/closed payloads are destroyed before this call returns.
    bool PushUniversalDataToLord(TUniquePtr<FServerSideUniversalData> InUniversalData);
    // Always consumes every entry in InUniversalData. The bounded producer chunks amortize the
    // admission and queue-state locks without changing FIFO order or the per-message limits.
    int32 PushUniversalDataBatchToLord(
        TUniquePtr<FServerSideUniversalData>* InUniversalData,
        int32 TransferCount);
    void PushLordStatusToSlave(double InTimeSeconds);

    // Send Message to Client.
    void PushMessageToClient(const FTsRepRouterRoute& InPlayerUniqueId, uint8 InPriority, TArray<uint8>&& InData);
    void PushMessageToClient(const FTsRepRouterRoute& InPlayerUniqueId, uint8 InPriority, const void* InData, SIZE_T PayloadBytes);

private:
#if WITH_DEV_AUTOMATION_TESTS
    friend class FTsRepWireCompat_RouterQueue_UniversalPayloadOwnership;
    friend class FTsRepRouterExclusiveSocketTest;
    friend class FTsRepRouterLegacyIPv4HolderTest;
    friend class FTsRepRouterProtocolDispatchTest;
    friend class FTsRepRouterProtocolEgressTest;
    friend class FTsRepRouterSendWindowTest;
    friend class FTsRepRouterLocalRelayTest;
    friend class FTsRepRouterRegistrationTransportTest;
    friend class FTsRepIPv6DiagnosticsRouterTest;
#endif
    static FSocket* CreateLordRouterSocket(uint16 Port, FString* OutError = nullptr);
    mutable FCriticalSection ReadinessFailureMutex;
    FTsRepPortOwner LastPortOwner;
    int32 LastBindSocketError = 0;
    uint64 ConsecutiveLordBindFailures = 0;
    double LastLordBindFailureLogSeconds = 0;
    double NextLordBindAttemptSeconds = 0;
    uint64 IncompatibleLordPackets = 0;
    double LastIncompatibleLordPacketLogSeconds = 0;
    bool bForeignPortOwner = false;
    TLockFreePointerListFIFO<FSlaveToLordPort, 0> PendingToSentLordPortList;
    TLockFreePointerListFIFO<FServerSideUniversalData, 0> PendingToSentLordUniversalDataList;
    TLockFreePointerListFIFO<FServerToSlaveLordStatus, 0> PendingToSentSlaveLordStatusList;
    TLockFreePointerListFIFO<FMessageToClient, 0> PendingMessageToClientList_LowPriority;
    TLockFreePointerListFIFO<FMessageToClient, 0> PendingMessageToClientList_MiddlePriority;
    TLockFreePointerListFIFO<FMessageToClient, 0> PendingMessageToClientList_HighPriority;
    TAtomic<int32> PendingClientMessageCount{ 0 };
    TAtomic<int64> PendingClientMessageBytes{ 0 };
    struct FClientQueueUsage { int32 Items = 0; int64 Bytes = 0; };
    // Protected by ProducerAdmissionMutex; covers both ingress FIFO and all priority caches.
    TMap<FTsRepRouterRoute, FClientQueueUsage> ClientQueueUsage;

	// Every producer holds this through its final queue push. Stop closes admission while holding
	// the same lock, which guarantees DoStop cannot drain just before an in-flight producer pushes.
	FCriticalSection ProducerAdmissionMutex;
	bool bAcceptingMessages = false;

	// Count and owned payload bytes cover FIFO, deferred retry, and the consumer's in-flight
	// datagram until that datagram is sent or explicitly destroyed.
	FCriticalSection UniversalTransferQueueStateMutex;
	int32 PendingUniversalTransferCount = 0;
	int64 PendingUniversalTransferPayloadBytes = 0;
	TArray<FServerSideUniversalData*> DeferredUniversalTransfers;
    // Same per-peer queue limits on the DS->Lord hop; protected by UniversalTransferQueueStateMutex.
    TMap<FTsRepRouterRoute, FClientQueueUsage> UniversalClientQueueUsage;
	// Router-thread-only writer. Owning it on the runnable avoids a function-static guard and a
	// repeated Reserve/FMemory::GetAllocSize path on every universal drain.
	FTsRepWriter UniversalTransferWriter;

    // Lord Side.
	TMap<uint16, FLordSideSlaveInfo> SlaveInfos;
    TsRepRouterProtocol::FDSBootRegistry DSBootRegistry;
	// The last liveness sweep sample. Used to avoid treating a paused Lord
	// router as evidence that every slave disconnected.
	double LastLordHeartbeatSweepSeconds = 0.0;
    uint16 GetNumClientsAccumulated() const;

    // Slave Side.
    uint16 DSPort = 0;
    uint16 TsRepPort = 0;
    const FGuid InstanceId=FGuid::NewGuid();
    mutable FCriticalSection RegistrationMutex;
    TsRepRouterProtocol::FRegistrationState Registration;
    double LastRegistrationSentSeconds = 0;
    double LastIncompatibilityLogSeconds = 0;
    double LordActiveTimeSeconds = 0.0f;
    double SlaveCreatedTimeSeconds = 0.0f;
    bool IsLordAlive() const;
    bool IsOkToCheckLord() const;

    FThreadSafeBool bRunning;
    FThreadSafeBool bLord;
    FEventRef RouterWake;
    // Published once with bSlaveSocketInitialized. The driver joins this router before Main.
    FTsRepRunnable* MainWorker = nullptr;
    uint16 LocalSourcePort = 0;
    bool bWakeMainAfterReceive = false;
    int32 LocalRelayPackets = 0;
    double LocalRelaySeconds = 0.0;
    // Two default Lord receive passes, still bounded if Main stalls.
    static constexpr int32 MaxLocalClientPackets = 8192;
    FCriticalSection LocalClientMutex;
    TDeque<TArray<uint8>> LocalClientPackets;
    bool IsLocalSlave(const FLordSideSlaveInfo& Slave) const;
    bool RelayLocalClientTransfer(const FServerSideUniversalData& Transfer);
    bool QueueLocalClientPacket(const FTsRepEndpointKey& Endpoint, const void* Data, int32 BytesReceived);

    // To Connect with Slave.
    FSocket* RouterReceivingSocket = nullptr;
    // The driver initializes all socket and destination fields before
    // publishing them to Run() with this flag.
    TAtomic<bool> bSlaveSocketInitialized{false};
    FSocket* SlaveSendingSocket = nullptr;
    TSharedPtr<FInternetAddr> RouterSenderAddress;
    TSharedPtr<FInternetAddr> LordRouterAddress;
    TArray<uint8> RouterReceiveBuffer;

    // Non-Lock free.
    FClientMessageCache MessageToClientCacheHighPriority;
    FClientMessageCache MessageToClientCacheLowPriority;
    TDeque<FTsRepRouterRoute> ActiveHighPriorityClients;
    TDeque<FTsRepRouterRoute> ActiveLowPriorityClients;
    TMap<FTsRepRouterRoute, FClientBandwidthTracker> ClientBandwidthTrackers;
    // Router-thread only. Early send notifications share one 10 ms budget.
    uint64 ClientSendTickId = 0;
    double ClientByteWindowStart = 0.0;
    SIZE_T ClientBytesRemaining = 0;
    double LastClientStatePruneTimeSeconds = 0.0;
    // END.


    void LordTick();
    void LordHeartbeatTick();
    void SlaveTick(double WindowTimeSeconds = FPlatformTime::Seconds());
    uint32 ProcessClientMessages(
        auto& LockFreeFIFOQueue,
        FClientMessageCache& MessageCache,
        TDeque<FTsRepRouterRoute>& ActiveClients,
        int32 MaxMessagesToDrain);
	SIZE_T ProcessMessagesToClient(
		FClientMessageCache& MessageCache,
		TDeque<FTsRepRouterRoute>& ActiveClients,
		SIZE_T MaxBytesThisPass,
		int32 MaxWorkItemsThisPass,
		int32 BufferSizeLimitation,
		SIZE_T& InOutGlobalBytesRemaining,
		int32& InOutWorkItemsRemaining,
		bool& OutHitPassByteLimit);
    void ReleaseClientMessage(const FTsRepRouterRoute& PlayerUniqueId, SIZE_T PayloadBytes);
    void ProcessLordPortRegistration();
    void ProcessUniversalDataTransfers();
	FServerSideUniversalData* TakeNextUniversalTransfer();
	void DeferUniversalTransfer(FServerSideUniversalData* Transfer);
	void ReleaseUniversalTransfers(FServerSideUniversalData* const* Transfers, int32 TransferCount);
	void GetUniversalTransferQueueState(int32& OutCount, int64& OutPayloadBytes);
    void PruneInactiveClientState(double CurrentTimeSeconds);
    void UpdateLordStatusCache();
    void PeriodicLordRegistration();

    // New optimized methods for LordTick
    void ProcessRouterMessage(ERouterMsgType RouterMsgType, FTsRepReader& Reader, const FTsRepEndpointKey& Endpoint, const void* Data, int32 BytesReceived);
    void ProcessSlaveMessage(ERouterMsgType RouterMsgType, FTsRepReader& Reader, SIZE_T DatagramBytes, uint16 SourcePort);
    void ProcessSlaveUniversalData(FTsRepReader& Reader, uint16 OutFromDSPort, FLordSideSlaveInfo* SourceSlaveInfo);
    void ProcessSlaveUniversalDataBatch(FTsRepReader& Reader, uint16 OutFromDSPort, FLordSideSlaveInfo* SourceSlaveInfo, uint16 RecordCount);
    void ProcessPlayerTravelData(FTsRepReader& CheckTsRepReader, uint16 OutFromDSPort, uint16 ToDSPort, FLordSideSlaveInfo* SourceSlaveInfo, void* DataBlock, SIZE_T DataSizeLeft);
    void ProcessClientMessageData(FTsRepReader& CheckTsRepReader, FLordSideSlaveInfo& Slave);
    void ProcessClientMessage(uint16 OutDSPort, const FTsRepEndpointKey& Endpoint, const void* Data, int32 BytesReceived);

    // Counts + throttled-logs a datagram the Lord could not route (unknown kind, or a Lord->Slave
    // kind arriving at the Lord). The router port is internet-reachable, so this must never
    // ensure/check; see the comment at the definition. Router thread only; no synchronization.
    void ReportDroppedRouterDatagram(ERouterMsgType RouterMsgType, const FTsRepEndpointKey& Endpoint, int32 BytesReceived);
    uint64 DroppedRouterDatagramCount = 0;
    uint64 DroppedRouterDatagramCountAtLastLog = 0;
    double LastDroppedRouterDatagramLogTime = 0.0;
    double LastReceiveBudgetLogTime = 0.0;

    void DoStop();
};

class REPMULTITHREADS_API FTsRepRouter
{
public:
    // Lock-free after the first successful creation. During module shutdown this returns the
    // stopped, non-accepting runnable until every external producer has been joined.
    static FTsRepRouterRunnable* GetTsRouterThread();
    // For server workers only. They are joined before the retained runnable is destroyed.
    static FTsRepRouterRunnable* GetPublishedRouter() { return PublishedRouterRunnable.Load(); }

    // Phase 1: close admission and join the router thread, but retain and publish the runnable as
    // a safe sink for replication producers that are still unwinding.
    static void StopAndJoin();

    // Phase 2: call only after all external producers have stopped. This withdraws and destroys
    // the retained runnable; no caller may keep or acquire a router pointer after this point.
    static void FinalizeShutdown();

    // Driver teardown has the same two phases as module shutdown but leaves
    // the process ready for another dedicated world.
    static void FinalizeShutdownForRestart();

private:
    static void FinalizeShutdownInternal(bool bAllowRestart);
    static FCriticalSection ThreadLifecycleMutex;
    static bool bShuttingDown;
    static TAtomic<FTsRepRouterRunnable*> PublishedRouterRunnable;
    static TUniquePtr<FTsRepRouterRunnable> TsRepRouterRunnable;
    static TUniquePtr<FRunnableThread> TsRepRouterThread;
};
