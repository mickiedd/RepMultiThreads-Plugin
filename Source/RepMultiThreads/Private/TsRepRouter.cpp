// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepRouter.h"
#include "RmtBenchmarkCounters.h"
#include "TsRepIPv6Diagnostics.h"
#include "TsRepSocket.h"
#include "TsRep.h"
#include "TsRepProtocal.h"
#include "TsRepRouterQueuePolicy.h"
#include "TsRepWireCompat.h"
#include "Common/UdpSocketBuilder.h"
#include "TsRepThread.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

#define ROUTER_THREAD_STACK_SIZE 8 * 1024 * 1024

// Target tick interval for router thread (10ms = 100 ticks per second)
static constexpr double kRouterTickIntervalSeconds = 0.01;

DEFINE_LOG_CATEGORY(LogTsRepRouter);

static bool IsTsRepAcceptanceRouterEvidenceEnabled()
{
#if WITH_DEV_AUTOMATION_TESTS
    static const bool bEnabled = FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance"));
    return bEnabled;
#else
    return false;
#endif
}

static uint64 TsRepAcceptanceDatagramHash(const void* Data, const int32 Size)
{
    // The relay computes the same FNV-1a value over the exact public UDP frame.
    uint64 Hash = 14695981039346656037ull;
    const uint8* Bytes = static_cast<const uint8*>(Data);
    for (int32 Index = 0; Index < Size; ++Index)
    {
        Hash = (Hash ^ Bytes[Index]) * 1099511628211ull;
    }
    return Hash;
}

bool TryParseTsRepRouterPort(const FString& Value, uint16& OutPort)
{
    OutPort = 0;
    if (Value.IsEmpty()) return false;
    uint32 Parsed = 0;
    for (const TCHAR Character : Value)
    {
        if (Character < TEXT('0') || Character > TEXT('9')) return false;
        Parsed = Parsed * 10 + (Character - TEXT('0'));
        if (Parsed > MAX_uint16) return false;
    }
    if (Parsed == 0) return false;
    OutPort = static_cast<uint16>(Parsed);
    return true;
}

uint16 GetTsRepRouterPort()
{
    static const uint16 Port = []()
    {
        uint16 Selected = 9527;
        FString Override;
        const bool bHasOverride = FParse::Value(FCommandLine::Get(), TEXT("TsRepRouterPort="), Override);
        if (bHasOverride && !TryParseTsRepRouterPort(Override, Selected))
            UE_LOG(LogTsRepRouter, Fatal, TEXT("Invalid -TsRepRouterPort: expected an integer from 1 through 65535."));
        return Selected;
    }();
    return Port;
}

DECLARE_STATS_GROUP(TEXT("Stat TsRepRouter"), STATGROUP_TsRepRouter, STATCAT_Advanced);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Tick"), STAT_TsRepRouter_Tick, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Tick1"), STAT_TsRepRouter_Tick1, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Tick2"), STAT_TsRepRouter_Tick2, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Tick3"), STAT_TsRepRouter_Tick3, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Slave Tick"), STAT_TsRepRouter_SlaveTick, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Slave Tick1"), STAT_TsRepRouter_SlaveTick1, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Slave Tick2"), STAT_TsRepRouter_SlaveTick2, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Slave Tick3"), STAT_TsRepRouter_SlaveTick3, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Slave Tick4"), STAT_TsRepRouter_SlaveTick4, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Slave Tick5"), STAT_TsRepRouter_SlaveTick5, STATGROUP_TsRepRouter);

DECLARE_CYCLE_STAT(TEXT("TsRepRouter Wait Time"), STAT_TsRepRouter_TickWait, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick"), STAT_TsRepRouter_LordTick, STATGROUP_TsRepRouter);
// Memory.
DECLARE_MEMORY_STAT( TEXT( "TsRepRouter Memory" ), STAT_TsRepRouter_Memory, STATGROUP_TsRepRouter );

// Add detailed STATs for LordTick bottleneck analysis
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick RecvLoop"), STAT_TsRepRouter_LordTick_RecvLoop, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick RecvFrom"), STAT_TsRepRouter_LordTick_RecvFrom, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick Dispatch"), STAT_TsRepRouter_LordTick_Dispatch, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick UniversalTravelFailedAlert"), STAT_TsRepRouter_LordTick_UniversalTravelFailedAlert, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick SlaveMsg"), STAT_TsRepRouter_LordTick_SlaveMsg, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick SlaveMsg Update"), STAT_TsRepRouter_LordTick_SlaveMsg_Update, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick SlaveMsg Create"), STAT_TsRepRouter_LordTick_SlaveMsg_Create, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick SlaveMsg Heartbeat"), STAT_TsRepRouter_LordTick_SlaveMsg_Heartbeat, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick SlaveMsg UniversalData"), STAT_TsRepRouter_LordTick_SlaveMsg_UniversalData, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick UniversalData PlayerTravel"), STAT_TsRepRouter_LordTick_UniversalData_PlayerTravel, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick UniversalData ClientMessage"), STAT_TsRepRouter_LordTick_UniversalData_ClientMessage, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick ClientMsg"), STAT_TsRepRouter_LordTick_ClientMsg, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick ClientMsg Transfer"), STAT_TsRepRouter_LordTick_ClientMsg_Transfer, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick UnknownMsg"), STAT_TsRepRouter_LordTick_UnknownMsg, STATGROUP_TsRepRouter);

// Add new stat declarations for deeper function calls
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick SlaveMsg Update Tick"), STAT_TsRepRouter_LordTick_SlaveMsg_Update_Tick, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick SlaveMsg Update Destroy"), STAT_TsRepRouter_LordTick_SlaveMsg_Update_Destroy, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick SlaveMsg Create Init"), STAT_TsRepRouter_LordTick_SlaveMsg_Create_Init, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick UniversalData PlayerTravel SendUniversalObjectSpecifyData"), STAT_TsRepRouter_LordTick_UniversalData_PlayerTravel_SendUniversalObjectSpecifyData, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick UniversalData PlayerTravel TravelFailed"), STAT_TsRepRouter_LordTick_UniversalData_PlayerTravel_TravelFailed, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick UniversalData PlayerTravel TravelFailedNoParam"), STAT_TsRepRouter_LordTick_UniversalData_PlayerTravel_TravelFailedNoParam, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick UniversalData ClientMessage Push"), STAT_TsRepRouter_LordTick_UniversalData_ClientMessage_Push, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter LordTick ClientMsg Transfer TransferData"), STAT_TsRepRouter_LordTick_ClientMsg_Transfer_TransferData, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Forward Buffer Build"), STAT_TsRepRouter_ForwardBufferBuild, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Forward Socket Send"), STAT_TsRepRouter_ForwardSocketSend, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Client Socket Send"), STAT_TsRepRouter_ClientSocketSend, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Universal Drain"), STAT_TsRepRouter_UniversalDrain, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Universal Buffer Build"), STAT_TsRepRouter_UniversalBufferBuild, STATGROUP_TsRepRouter);
DECLARE_CYCLE_STAT(TEXT("TsRepRouter Universal Socket Send"), STAT_TsRepRouter_UniversalSocketSend, STATGROUP_TsRepRouter);

DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Packets"), STAT_TsRepRouter_ReceivePackets, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Bytes"), STAT_TsRepRouter_ReceiveBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Empty Packets"), STAT_TsRepRouter_ReceiveEmptyPackets, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Packets Per Tick"), STAT_TsRepRouter_ReceivePacketsPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Bytes Per Tick"), STAT_TsRepRouter_ReceiveBytesPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Time Budget Exits"), STAT_TsRepRouter_ReceiveTimeBudgetExits, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Packet Budget Exits"), STAT_TsRepRouter_ReceivePacketBudgetExits, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Budget Exits With Pending Data"), STAT_TsRepRouter_ReceiveBudgetExitsWithPendingData, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Budget Exits Without Pending Data"), STAT_TsRepRouter_ReceiveBudgetExitsWithoutPendingData, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Pending Datagram Bytes At Budget Exit"), STAT_TsRepRouter_ReceivePendingDatagramBytesAtBudgetExit, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Budget Elapsed Microseconds"), STAT_TsRepRouter_ReceiveBudgetElapsedMicroseconds, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Receive Budget Overrun Microseconds"), STAT_TsRepRouter_ReceiveBudgetOverrunMicroseconds, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Lord Active Slaves Per Tick"), STAT_TsRepRouter_LordActiveSlavesPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Lord Dead Slaves Per Tick"), STAT_TsRepRouter_LordDeadSlavesPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Forward Packets"), STAT_TsRepRouter_ForwardPackets, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Forward Bytes"), STAT_TsRepRouter_ForwardBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Forward Buffer Grows"), STAT_TsRepRouter_ForwardBufferGrows, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Forward Send Failures"), STAT_TsRepRouter_ForwardSendFailures, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Forward Partial Sends"), STAT_TsRepRouter_ForwardPartialSends, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Forward Oversized Packets"), STAT_TsRepRouter_ForwardOversizedPackets, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Depth"), STAT_TsRepRouter_ClientQueueDepth, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Payload Bytes"), STAT_TsRepRouter_ClientQueuePayloadBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Accepted Messages"), STAT_TsRepRouter_ClientQueueAcceptedMessages, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Accepted Payload Bytes"), STAT_TsRepRouter_ClientQueueAcceptedPayloadBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Admission Drops"), STAT_TsRepRouter_ClientQueueAdmissionDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Admission Dropped Bytes"), STAT_TsRepRouter_ClientQueueAdmissionDroppedBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Closed Drops"), STAT_TsRepRouter_ClientQueueClosedDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Message Limit Drops"), STAT_TsRepRouter_ClientQueueMessageLimitDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Byte Limit Drops"), STAT_TsRepRouter_ClientQueueByteLimitDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Low Priority Message Reservation Drops"), STAT_TsRepRouter_ClientQueueLowPriorityMessageReservationDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Low Priority Byte Reservation Drops"), STAT_TsRepRouter_ClientQueueLowPriorityByteReservationDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Invalid Payload Drops"), STAT_TsRepRouter_ClientQueueInvalidPayloadDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Invalid Endpoint Drops"), STAT_TsRepRouter_ClientInvalidEndpointDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client FIFO Messages Drained Per Tick"), STAT_TsRepRouter_ClientFifoMessagesDrainedPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client FIFO Drain Limit Hits"), STAT_TsRepRouter_ClientFifoDrainLimitHits, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Address Cache Entries"), STAT_TsRepRouter_ClientAddressCacheEntries, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Address Cache Misses"), STAT_TsRepRouter_ClientAddressCacheMisses, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Send Packets"), STAT_TsRepRouter_ClientSendPackets, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Send Bytes"), STAT_TsRepRouter_ClientSendBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client High Priority Bytes Per Tick"), STAT_TsRepRouter_ClientHighPriorityBytesPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Low Priority Bytes Per Tick"), STAT_TsRepRouter_ClientLowPriorityBytesPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client High Priority Work Items Per Tick"), STAT_TsRepRouter_ClientHighPriorityWorkItemsPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Low Priority Work Items Per Tick"), STAT_TsRepRouter_ClientLowPriorityWorkItemsPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client High Priority Byte Reservation Exits"), STAT_TsRepRouter_ClientHighPriorityByteReservationExits, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client High Priority Work Reservation Exits"), STAT_TsRepRouter_ClientHighPriorityWorkReservationExits, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Send Failures"), STAT_TsRepRouter_ClientSendFailures, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Send Failure Deferrals"), STAT_TsRepRouter_ClientSendFailureDeferrals, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Partial Sends"), STAT_TsRepRouter_ClientPartialSends, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Oversized Drops"), STAT_TsRepRouter_ClientOversizedDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Send Work Items Per Tick"), STAT_TsRepRouter_ClientSendWorkItemsPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Send Work Limit Exits"), STAT_TsRepRouter_ClientSendWorkLimitExits, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Global Budget Exits"), STAT_TsRepRouter_ClientGlobalBudgetExits, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Per-Client Budget Deferrals"), STAT_TsRepRouter_ClientPerClientBudgetDeferrals, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Rate Deferrals"), STAT_TsRepRouter_ClientRateDeferrals, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Recovery Rate Deferrals"), STAT_TsRepRouter_ClientRecoveryRateDeferrals, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Peer Queue Drops"), STAT_TsRepRouter_ClientPeerQueueDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Client Queue Expired Drops"), STAT_TsRepRouter_ClientQueueExpiredDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Depth"), STAT_TsRepRouter_UniversalQueueDepth, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Payload Bytes"), STAT_TsRepRouter_UniversalQueuePayloadBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Accepted Messages"), STAT_TsRepRouter_UniversalQueueAcceptedMessages, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Accepted Payload Bytes"), STAT_TsRepRouter_UniversalQueueAcceptedPayloadBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Dropped Messages"), STAT_TsRepRouter_UniversalQueueDroppedMessages, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Dropped Payload Bytes"), STAT_TsRepRouter_UniversalQueueDroppedPayloadBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Message Limit Drops"), STAT_TsRepRouter_UniversalQueueMessageLimitDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Byte Limit Drops"), STAT_TsRepRouter_UniversalQueueByteLimitDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Oversized Drops"), STAT_TsRepRouter_UniversalQueueOversizedDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Invalid Drops"), STAT_TsRepRouter_UniversalQueueInvalidDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Queue Closed Drops"), STAT_TsRepRouter_UniversalQueueClosedDrops, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Deferred Retry Depth"), STAT_TsRepRouter_UniversalDeferredRetryDepth, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Packets Per Tick"), STAT_TsRepRouter_UniversalPacketsPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Bytes Per Tick"), STAT_TsRepRouter_UniversalBytesPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Drain Calls"), STAT_TsRepRouter_UniversalDrainCalls, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Active Drain Calls"), STAT_TsRepRouter_UniversalActiveDrainCalls, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Built Datagrams"), STAT_TsRepRouter_UniversalBuiltDatagrams, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Built Messages"), STAT_TsRepRouter_UniversalBuiltMessages, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Built Bytes"), STAT_TsRepRouter_UniversalBuiltBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Socket Send Calls"), STAT_TsRepRouter_UniversalSocketSendCalls, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Socket Requested Bytes"), STAT_TsRepRouter_UniversalSocketRequestedBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Send Precondition Failures"), STAT_TsRepRouter_UniversalSendPreconditionFailures, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Writer Overflow Failures"), STAT_TsRepRouter_UniversalWriterOverflowFailures, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Socket Unavailable Failures"), STAT_TsRepRouter_UniversalSocketUnavailableFailures, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Address Unavailable Failures"), STAT_TsRepRouter_UniversalAddressUnavailableFailures, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Send Packets"), STAT_TsRepRouter_UniversalSendPackets, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Send Bytes"), STAT_TsRepRouter_UniversalSendBytes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Send Failures"), STAT_TsRepRouter_UniversalSendFailures, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Send Failure Deferrals"), STAT_TsRepRouter_UniversalSendFailureDeferrals, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Send Retry Messages"), STAT_TsRepRouter_UniversalSendRetryMessages, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Partial Sends"), STAT_TsRepRouter_UniversalPartialSends, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Time Budget Exits"), STAT_TsRepRouter_UniversalTimeBudgetExits, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Packet Budget Exits"), STAT_TsRepRouter_UniversalPacketBudgetExits, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Messages Per Tick"), STAT_TsRepRouter_UniversalMessagesPerTick, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Send Messages"), STAT_TsRepRouter_UniversalSendMessages, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Batched Datagrams"), STAT_TsRepRouter_UniversalBatchedDatagrams, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Batch Messages"), STAT_TsRepRouter_UniversalBatchMessages, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Legacy Datagrams"), STAT_TsRepRouter_UniversalLegacyDatagrams, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Batch Full Flushes"), STAT_TsRepRouter_UniversalBatchFullFlushes, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Batch Oversized Messages"), STAT_TsRepRouter_UniversalBatchOversizedMessages, STATGROUP_TsRepRouter);
DECLARE_DWORD_COUNTER_STAT(TEXT("TsRepRouter Universal Batch Malformed Datagrams"), STAT_TsRepRouter_UniversalBatchMalformedDatagrams, STATGROUP_TsRepRouter);

DECLARE_DWORD_COUNTER_STAT(TEXT("High Priority FIFO Messages Drained Per Tick"), STAT_HighPriorityBuffersCount, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("Middle Priority FIFO Messages Drained Per Tick"), STAT_MiddlePriorityBuffersCount, STATGROUP_Net);
DECLARE_DWORD_COUNTER_STAT(TEXT("Low Priority FIFO Messages Drained Per Tick"), STAT_LowPriorityBuffersCount, STATGROUP_Net);

float GLordActiveTolerantTime = 1.0f; // 1 s
FAutoConsoleVariableRef CVarLordActiveTolerantTime(
	TEXT("tsrep.LordActiveTolerantTime"),
	GLordActiveTolerantTime,
	TEXT("Threshold that, when Lord Active time overdue, will try to create a Lord Router locally.")
	);

float GSlaveActiveTolerantTime = 2.0f; // 1 s
FAutoConsoleVariableRef CVarSlaveActiveTolerantTime(
	TEXT("tsrep.SlaveActiveTolerantTime"),
	GSlaveActiveTolerantTime,
	TEXT("Threshold that, when Slave Active time overdue, will remove it directly.")
	);

float GSlaveSendPortToLordSecondsDelta = 0.500f; // 500 ms
FAutoConsoleVariableRef CVarSlaveSendPortToLordSecondsDelta(
	TEXT("tsrep.SlaveSendPortToLordSecondsDelta"),
	GSlaveSendPortToLordSecondsDelta,
	TEXT("Will send Port to Lord to Keep Alive with this Delta TimeSeconds.")
	);

float GSlaveCheckLordStatusDeltaTime = 0.500f; // 500 ms
FAutoConsoleVariableRef CVarSlaveCheckLordStatusDeltaTime(
    TEXT("tsrep.SlaveCheckLordStatusDeltaTime"),
    GSlaveCheckLordStatusDeltaTime,
	TEXT("Will check if Lord is Alive when Slave created after this time seconds.")
	);

float GRouterDropLogIntervalSeconds = 60.0f;
FAutoConsoleVariableRef CVarRouterDropLogIntervalSeconds(
	TEXT("tsrep.RouterDropLogIntervalSeconds"),
	GRouterDropLogIntervalSeconds,
	TEXT("Minimum seconds between 'dropped unroutable datagram' log lines on the Lord router (default 60). ")
	TEXT("The public router port receives internet scan traffic; drops are always counted, this only throttles the log. 0 = log every drop.")
);

float GLordReceiveDataLoopLimitation = 0.010f; // 10 ms
FAutoConsoleVariableRef CVarLordReceiveDataLoopLimitation(
    TEXT("tsrep.LordReceiveDataLoopLimitation"),
    GLordReceiveDataLoopLimitation,
	TEXT("Maximum seconds spent in the Lord receive/dispatch loop per router tick (default: 0.010; <= 0 disables the time budget).")
);

int32 GLordMaxPacketsPerTick = 4096;
FAutoConsoleVariableRef CVarLordMaxPacketsPerTick(
    TEXT("tsrep.LordMaxPacketsPerTick"),
    GLordMaxPacketsPerTick,
    TEXT("Maximum datagrams processed by the Lord router in one tick (default: 4096).")
);

float GRouterBudgetLogIntervalSeconds = 5.0f;
FAutoConsoleVariableRef CVarRouterBudgetLogIntervalSeconds(
    TEXT("tsrep.RouterBudgetLogIntervalSeconds"),
    GRouterBudgetLogIntervalSeconds,
    TEXT("Minimum seconds between Lord router receive-budget warning logs (default: 5; 0 disables logs).")
);

int32 GSlaveMaxBytesPerTick = 500 * 1024; // 500 KB
FAutoConsoleVariableRef CVarSlaveMaxBytesPerTick(
	TEXT("tsrep.SlaveMaxBytesPerTick"),
	GSlaveMaxBytesPerTick,
	TEXT("Maximum bytes sent to all clients per 10 ms router window, including early wakes (default: 500KB).")
);

int32 GClientMaxQueuedMessages = TsRepRouterQueuePolicy::ClientQueueDefaultMaxMessages;
FAutoConsoleVariableRef CVarClientMaxQueuedMessages(
	TEXT("tsrep.ClientMaxQueuedMessages"),
	GClientMaxQueuedMessages,
	TEXT("Maximum admitted router-to-client messages across FIFO and send caches (default: 32768; <= 0 disables this limit). Newest messages are dropped at the cap.")
);

int32 GClientMaxQueuedPayloadBytes = static_cast<int32>(TsRepRouterQueuePolicy::ClientQueueDefaultMaxPayloadBytes);
FAutoConsoleVariableRef CVarClientMaxQueuedPayloadBytes(
	TEXT("tsrep.ClientMaxQueuedPayloadBytes"),
	GClientMaxQueuedPayloadBytes,
	TEXT("Maximum admitted router-to-client payload bytes (default: 64 MiB; <= 0 disables this limit). Newest messages are dropped at the cap.")
);

int32 GClientHighPriorityReservedQueueMessages =
	TsRepRouterQueuePolicy::ClientDefaultHighPriorityReservedQueueMessages;
FAutoConsoleVariableRef CVarClientHighPriorityReservedQueueMessages(
	TEXT("tsrep.ClientHighPriorityReservedQueueMessages"),
	GClientHighPriorityReservedQueueMessages,
	TEXT("Message slots within the enabled client queue cap reserved from low-priority admission for high-priority traffic (default: 4096; <= 0 disables the reservation).")
);

int32 GClientHighPriorityReservedQueuePayloadBytes = static_cast<int32>(
	TsRepRouterQueuePolicy::ClientDefaultHighPriorityReservedQueuePayloadBytes);
FAutoConsoleVariableRef CVarClientHighPriorityReservedQueuePayloadBytes(
	TEXT("tsrep.ClientHighPriorityReservedQueuePayloadBytes"),
	GClientHighPriorityReservedQueuePayloadBytes,
	TEXT("Payload bytes within the enabled client queue cap reserved from low-priority admission for high-priority traffic (default: 4 MiB; <= 0 disables the reservation).")
);

int32 GClientFifoDrainLimitPerPriority = TsRepRouterQueuePolicy::ClientDefaultFifoDrainLimitPerPriority;
FAutoConsoleVariableRef CVarClientFifoDrainLimitPerPriority(
	TEXT("tsrep.ClientFifoDrainLimitPerPriority"),
	GClientFifoDrainLimitPerPriority,
	TEXT("Maximum messages moved from each client-priority FIFO into send caches per router tick (default: 2048; minimum: 1).")
);

int32 GClientSendWorkLimit = TsRepRouterQueuePolicy::ClientDefaultSendWorkLimit;
FAutoConsoleVariableRef CVarClientSendWorkLimit(
	TEXT("tsrep.ClientSendWorkLimit"),
	GClientSendWorkLimit,
	TEXT("Maximum client messages examined, sent, retried, or dropped per router tick across all priorities (default: 4096; minimum: 1).")
);

int32 GClientLowPriorityReservedBytes = TsRepRouterQueuePolicy::ClientDefaultLowPriorityReservedBytes;
FAutoConsoleVariableRef CVarClientLowPriorityReservedBytes(
	TEXT("tsrep.ClientLowPriorityReservedBytes"),
	GClientLowPriorityReservedBytes,
	TEXT("Bytes reserved from the shared client tick budget when low-priority backlog exists (default: 64 KiB; <= 0 disables the reservation). One admissible high-priority datagram remains available when high-priority backlog also exists.")
);

int32 GClientLowPriorityReservedWorkItems = TsRepRouterQueuePolicy::ClientDefaultLowPriorityReservedWorkItems;
FAutoConsoleVariableRef CVarClientLowPriorityReservedWorkItems(
	TEXT("tsrep.ClientLowPriorityReservedWorkItems"),
	GClientLowPriorityReservedWorkItems,
	TEXT("Message examinations reserved from the shared client tick work budget when low-priority backlog exists (default: 512; <= 0 disables the reservation). One high-priority examination remains available when high-priority backlog also exists.")
);

float GUniversalTransferTimeBudgetSeconds = 0.005f;
FAutoConsoleVariableRef CVarUniversalTransferTimeBudgetSeconds(
    TEXT("tsrep.UniversalTransferTimeBudgetSeconds"),
    GUniversalTransferTimeBudgetSeconds,
    TEXT("Maximum seconds spent draining universal transfers per router tick (default: 0.005; <= 0 disables the time budget).")
);

int32 GUniversalTransferMaxPacketsPerTick = 512;
FAutoConsoleVariableRef CVarUniversalTransferMaxPacketsPerTick(
    TEXT("tsrep.UniversalTransferMaxPacketsPerTick"),
    GUniversalTransferMaxPacketsPerTick,
    TEXT("Maximum universal-transfer datagrams sent per router tick (default: 512; <= 0 disables the packet budget).")
);

int32 GUniversalTransferMaxQueuedMessages = TsRepRouterQueuePolicy::UniversalQueueDefaultMaxMessages;
FAutoConsoleVariableRef CVarUniversalTransferMaxQueuedMessages(
    TEXT("tsrep.UniversalTransferMaxQueuedMessages"),
    GUniversalTransferMaxQueuedMessages,
    TEXT("Maximum admitted Slave-to-Lord universal messages (default: 32768; <= 0 disables this limit). Newest messages are dropped at the cap.")
);

int32 GUniversalTransferMaxQueuedPayloadBytes = static_cast<int32>(TsRepRouterQueuePolicy::UniversalQueueDefaultMaxPayloadBytes);
FAutoConsoleVariableRef CVarUniversalTransferMaxQueuedPayloadBytes(
    TEXT("tsrep.UniversalTransferMaxQueuedPayloadBytes"),
    GUniversalTransferMaxQueuedPayloadBytes,
    TEXT("Maximum copied payload bytes admitted to the Slave-to-Lord universal queue (default: 64 MiB; <= 0 disables this limit). Newest messages are dropped at the cap.")
);

bool GUniversalTransferBatchEnabled = TsRepWireCompat::UniversalBatchDefaultEnabled;
FAutoConsoleVariableRef CVarUniversalTransferBatchEnabled(
    TEXT("tsrep.UniversalTransferBatchEnabled"),
    GUniversalTransferBatchEnabled,
    TEXT("Batch multiple Slave-to-Lord universal records into one datagram (default: false). Enable only after every possible Lord supports the batch wire type.")
);

int32 GUniversalTransferBatchMaxDatagramBytes = static_cast<int32>(TsRepWireCompat::UniversalBatchMaxDatagramBytes);
FAutoConsoleVariableRef CVarUniversalTransferBatchMaxDatagramBytes(
    TEXT("tsrep.UniversalTransferBatchMaxDatagramBytes"),
    GUniversalTransferBatchMaxDatagramBytes,
    TEXT("Maximum bytes in a batched universal-transfer datagram (default: 1200; clamped to the fixed receiver protocol limit).")
);

float GClientAddressCacheLifetimeSeconds = 60.0f;
FAutoConsoleVariableRef CVarClientAddressCacheLifetimeSeconds(
    TEXT("tsrep.ClientAddressCacheLifetimeSeconds"),
    GClientAddressCacheLifetimeSeconds,
    TEXT("Seconds to retain an inactive client router address and bandwidth state (default: 60; <= 0 disables pruning).")
);

static TAutoConsoleVariable<int32> CVarClientBytesPerSecond(TEXT("tsrep.ClientBytesPerSecond"), 1024 * 1024, TEXT("Total per-endpoint IPv4 UDP bytes/sec, including all retries/recovery. Minimum 1024."));
static TAutoConsoleVariable<int32> CVarClientBurstBytes(TEXT("tsrep.ClientBurstBytes"), 128 * 1024, TEXT("Total per-endpoint token burst; clamped to admit the largest valid datagram."));
static TAutoConsoleVariable<int32> CVarClientRetryBytesPerSecond(TEXT("tsrep.ClientRetryBytesPerSecond"), 128 * 1024, TEXT("Retry/recovery bytes/sec inside the total client budget. Minimum 1024."));
static TAutoConsoleVariable<int32> CVarClientRetryBurstBytes(TEXT("tsrep.ClientRetryBurstBytes"), 32 * 1024, TEXT("Retry burst inside the total client budget; clamped to one valid datagram."));
static TAutoConsoleVariable<int32> CVarClientQueueItemsPerPeer(TEXT("tsrep.ClientQueueItemsPerPeer"), 512, TEXT("Maximum queued datagrams per endpoint across all priorities. Minimum 1."));
static TAutoConsoleVariable<int32> CVarClientQueueBytesPerPeer(TEXT("tsrep.ClientQueueBytesPerPeer"), 512 * 1024, TEXT("Maximum queued payload bytes per endpoint across all priorities. Minimum one datagram."));
static TAutoConsoleVariable<float> CVarClientQueueMaxAge(TEXT("tsrep.ClientQueueMaxAgeSeconds"), 5.0f, TEXT("Maximum queued datagram age, including ingress FIFO time. Minimum 0.1 seconds."));
static TAutoConsoleVariable<int32> CVarClientWorkPerPeer(TEXT("tsrep.ClientWorkPerPeer"), 64, TEXT("Maximum send/drop examinations per endpoint per priority pass. Minimum 1."));

static TsRepClientFlowControl::FRateLimits GetClientRateLimits(int32 MaxDatagramBytes)
{
    // The router uses IPv4 endpoints. Charge UDP/IP overhead as well as protocol payload.
    const double MinimumBurst = FMath::Max(1, MaxDatagramBytes) + 28.0;
    return {static_cast<double>(FMath::Max(1024, CVarClientBytesPerSecond.GetValueOnAnyThread())),
        FMath::Max(MinimumBurst, static_cast<double>(CVarClientBurstBytes.GetValueOnAnyThread())),
        static_cast<double>(FMath::Max(1024, CVarClientRetryBytesPerSecond.GetValueOnAnyThread())),
        FMath::Max(MinimumBurst, static_cast<double>(CVarClientRetryBurstBytes.GetValueOnAnyThread()))};
}

int32 GPerClientMaxBytesPerTick = 50 * 1024; // Legacy additional tick ceiling; wall-clock budget also applies.
FAutoConsoleVariableRef CVarPerClientMaxBytesPerTick(
	TEXT("tsrep.PerClientMaxBytesPerTick"),
	GPerClientMaxBytesPerTick,
	TEXT("Maximum bytes sent to a single client per 10 ms router window, including early wakes (default: 50KB; <= 0 disables).")
);

int32 GSendBufferSizeHighPriority = 1 * 1024;
FAutoConsoleVariableRef CVarSendBufferSizeHighPriority(
    TEXT("tsrep.SendBufferSizeHighPriority"),
    GSendBufferSizeHighPriority,
    TEXT("")
);

int32 GSendBufferSizeLowPriority = 8 * 1024;
FAutoConsoleVariableRef CVarSendBufferSizeLowPriority(
    TEXT("tsrep.SendBufferSizeLowPriority"),
    GSendBufferSizeLowPriority,
    TEXT("")
);

bool GMiddlePriorityAsHighPriority = true;
FAutoConsoleVariableRef CVarMiddlePriorityAsHighPriority(
	TEXT("tsrep.MiddlePriorityAsHighPriority"),
	GMiddlePriorityAsHighPriority,
	TEXT("Whether to treat middle priority messages as high priority (default: true).")
);

void FLordSideSlaveInfo::Init(const uint16 InDSPort, const uint16 InSlavePort)
{
	DSPort = InDSPort;
	SlavePort = InSlavePort;
    FTsRepEndpointKey Loopback;
    FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), SlavePort, Loopback, true);
    SlaveAddress=TsRepSocket::Destination(Loopback,FNetworkProtocolTypes::IPv6);
	Tick();
	if (GIsTsRepThreadDebugEnabled)
	{
		UE_LOG(LogTsRepRouter, Log, TEXT("%s Slave[%d,%d] Create on Lord side."),
			ANSI_TO_TCHAR(__FUNCTION__),
			DSPort,
			SlavePort);
	}
}

void FLordSideSlaveInfo::Destroy()
{
	SlaveAddress.Reset();
	TransferBuffer.Empty();
    Routes.Empty();
}

void FLordSideSlaveInfo::TransferData(FSocket* InSenderSocket, const FTsRepEndpointKey& FromEndpoint, const void* InData, const int32 InDataSize)
{
	if (!InSenderSocket || !SlaveAddress.IsValid() || InDataSize < 0 || (InDataSize > 0 && !InData))
	{
		INC_DWORD_STAT(STAT_TsRepRouter_ForwardSendFailures);
		return;
	}

    if (InDataSize>static_cast<int32>(TsRepRouterProtocol::MaxPublicDatagram)) return;
    FTsRepWriter_RouterData Header(FromEndpoint,Instance,LordInstance);
    const int32 RoutingHeaderSize=static_cast<int32>(Header.GetDataSize());
    const int32 ForwardDataSize=RoutingHeaderSize+InDataSize;
    TransferBuffer.SetNumUninitialized(ForwardDataSize,EAllowShrinking::No);
    FMemory::Memcpy(TransferBuffer.GetData(),Header.GetData(),RoutingHeaderSize);
    FMemory::Memcpy(TransferBuffer.GetData()+RoutingHeaderSize,InData,InDataSize);

	int32 BytesSent = 0;
	bool bSent = false;
	{
		SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_ForwardSocketSend);
		bSent = InSenderSocket->SendTo(TransferBuffer.GetData(), ForwardDataSize, BytesSent, *SlaveAddress);
	}
	const TsRepRouterQueuePolicy::EDatagramSendOutcome SendOutcome =
		TsRepRouterQueuePolicy::ClassifyDatagramSendOutcome(bSent, BytesSent, ForwardDataSize);
	if (SendOutcome != TsRepRouterQueuePolicy::EDatagramSendOutcome::Failed)
	{
		INC_DWORD_STAT(STAT_TsRepRouter_ForwardPackets);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_ForwardBytes, BytesSent);
		if (SendOutcome == TsRepRouterQueuePolicy::EDatagramSendOutcome::Partial)
		{
			INC_DWORD_STAT(STAT_TsRepRouter_ForwardPartialSends);
		}
		if (GIsTsRepThreadDebugEnabled)
		{
			if (auto* Main = FTsRep::Thread()[ERepFun_Main]; !Main || !Main->IsValid())
			{
				UE_LOG(LogTsRepThread, Error, TEXT("!!! TsRep Worker Thread [%d] invalid. \n \t - \t%s"), FTsRep::Cache().DSPort, *FTsRep::ToString())
			}
		}
	}
	else
	{
		INC_DWORD_STAT(STAT_TsRepRouter_ForwardSendFailures);
	}
}

void FLordSideSlaveInfo::SendUniversalObjectSpecifyData(FSocket* InSenderSocket, const uint16 FromDSPort, const void* InData, const SIZE_T InDataSize) const
{
	if (!InSenderSocket || !SlaveAddress.IsValid() || InDataSize > TsRepRouterProtocol::MaxUniversalRecordBytes) return;
	FTsRepWriter_RouterData Writer(RouterMsg_SlaveUniversalData,Instance,LordInstance);
	Writer << FromDSPort;
	Writer.CopyFrom(InData, InDataSize);
	if (int32 BytesSent = 0;
		FTsRep::Instance().SendTo(InSenderSocket, Writer.GetBuffer(), Writer.GetDataSize(), BytesSent, *SlaveAddress))
	{
// Log the routing result.
	}
}

void FLordSideSlaveInfo::SendSlaveDeadAlert(FSocket* InSenderSocket, const uint16 InDeadDSPort) const
{
	if (!InSenderSocket || !SlaveAddress.IsValid()) return;
	FTsRepWriter_RouterData Writer(RouterMsg_SlaveDeadAlert,Instance,LordInstance);
	Writer << InDeadDSPort;
	if (int32 BytesSent = 0;
		FTsRep::Instance().SendTo(InSenderSocket, Writer.GetBuffer(), Writer.GetDataSize(), BytesSent, *SlaveAddress))
	{
// Log the routing result.
	}
}

void FLordSideSlaveInfo::SendUniversalTravelFailedAlert(FSocket* InSenderSocket, const uint16 PendingToDSPort, const void* InData, const SIZE_T InDataSize) const
{
	if (!InSenderSocket || !SlaveAddress.IsValid() || InDataSize > TsRepRouterProtocol::MaxUniversalRecordBytes) return;
	FTsRepWriter_RouterData Writer(RouterMsg_UniversalTravelFailedAlert,Instance,LordInstance);
	Writer << PendingToDSPort;
	Writer.CopyFrom(InData, InDataSize);
	if (int32 BytesSent = 0;
		FTsRep::Instance().SendTo(InSenderSocket, Writer.GetBuffer(), Writer.GetDataSize(), BytesSent, *SlaveAddress))
	{
// Log the routing result.
	}
}

void FLordSideSlaveInfo::SendHeartbeat(FSocket* InSenderSocket, const uint16 InNumClientsAccumulated) const
{
	if (!InSenderSocket || !SlaveAddress.IsValid()) return;
	FTsRepWriter_RouterData Writer(RouterMsg_SlaveHeartbeat,Instance,LordInstance);
	Writer << RegistrationSequence;
	Writer << InNumClientsAccumulated;
	if (int32 BytesSent = 0;
		FTsRep::Instance().SendTo(InSenderSocket, Writer.GetBuffer(), Writer.GetDataSize(), BytesSent, *SlaveAddress))
	{
// Log the routing result.
	}
}

void FLordSideSlaveInfo::Tick()
{
	Liveness.RecordActivity(FPlatformTime::Seconds());
}

bool FLordSideSlaveInfo::IsSlaveAlive(const double CurrentSeconds) const
{
	return Liveness.IsAlive(CurrentSeconds, GSlaveActiveTolerantTime);
}

uint32 FTsRepRouterRunnable::Run()
{
	// Lord & Slave router do not save status Actually,
	// So here we use Heartbeat to keep both Alive with time delta Threshold,
	// So that, if Lord/Slave is dead (act like Active time overdue Threshold), we should delete it,
	// Meanwhile, if the temp status keeper do not have Lord/Slave info, we should create one.
	// This info is a temp status, do not rely on it.
	while (bRunning)
	{
		if (!bSlaveSocketInitialized.Load())
		{
			RouterWake->Wait(10);
			continue;
		}
		const double StartTime = FPlatformTime::Seconds();
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(FTsRepRouterRunnable);
			SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_Tick)
			// First check if Lord router exist.
			{
				// Maybe use pipe?
				if (!IsLordAlive() && IsOkToCheckLord())
				{
					SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_Tick1)
					// Lord router Not exist.
					// Not Occupied by Other Proc.
					// So I'm going to be a Lord.
					// Only one Lord TsRepRouter Exists on the Server.
					LordInitRouterSocket();
				}
			}
			// Submit each bounded batch before receiving. When this process owns
			// the public port its loopback packets can pass validation and reach
			// the client scheduler in this tick, without waiting another 10 ms.
			// Keep registration first and drain each queue only once per tick.
			ProcessLordPortRegistration();
			ProcessUniversalDataTransfers();
			if (bLord)
			{
				// Is Lord.
				LordTick();
				SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_Tick2)
				LordHeartbeatTick();
			}
			// Always Tick Slave.
			{
				// Is Slave.
				SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_Tick3)
				SlaveTick();
			}
		}

		SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_TickWait)
		const double Now = FPlatformTime::Seconds();
		double SleepTime = kRouterTickIntervalSeconds - (Now - StartTime);
		if (PendingClientMessageCount.Load() > 0)
		{
			// An early wake must not postpone a backlogged client's next refill.
			SleepTime = FMath::Min(SleepTime, ClientByteWindowStart + kRouterTickIntervalSeconds - Now);
		}
		// Auto-reset coalesces overlapping batches. Socket polling still runs on
		// the normal timer when Main has no gameplay traffic to submit.
		if (SleepTime > 0.0)
			RouterWake->Wait(static_cast<uint32>(FMath::CeilToInt32(SleepTime * 1000.0)));
		else
			FPlatformProcess::Sleep(0.0f);
	}
	DoStop();
	return 0;
}

FString FTsRepRouterRunnable::GetReadinessFailureDetail(uint64* OutBindAttempts) const
{
    FScopeLock Lock(&ReadinessFailureMutex);
    if (OutBindAttempts) *OutBindAttempts = ConsecutiveLordBindFailures;
    return TsRepPortOwner::MakeFailureDetail(TS_REP_ROUTER_PORT, LastBindSocketError,
        LastPortOwner.Pid ? &LastPortOwner : nullptr, IncompatibleLordPackets > 0);
}

void FTsRepRouterRunnable::ReportIncompatibleLordPacket()
{
    if (IsReady()) return;
    FScopeLock Lock(&ReadinessFailureMutex);
    ++IncompatibleLordPackets;
    const double Now = FPlatformTime::Seconds();
    if (IncompatibleLordPackets == 1 || Now - LastIncompatibleLordPacketLogSeconds >= 10.0)
    {
        LastIncompatibleLordPacketLogSeconds = Now;
        UE_LOG(LogTsRepRouter, Warning,
            TEXT("[RouterProtocol] Received %llu router packets from an incompatible Lord (legacy envelope?) bind_attempts=%llu holder_pid=%u holder_exe='%s' holder_family=%s"),
            IncompatibleLordPackets, ConsecutiveLordBindFailures, LastPortOwner.Pid, *LastPortOwner.ImageName,
            LastPortOwner.bIPv6 ? TEXT("ipv6") : TEXT("ipv4"));
        TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterRegistrationRejected, TEXT("incompatible_lord_packet"));
    }
}

bool FTsRepRouterRunnable::AcceptLordEnvelope(
    const FGuid& Instance, const FGuid& LordInstance, const bool bHeartbeat, const uint64 Sequence)
{
    FScopeLock Lock(&RegistrationMutex);
    const double Now = FPlatformTime::Seconds();
    if (!bHeartbeat)
    {
        return Registration.AcceptData(InstanceId, Instance, LordInstance, Now);
    }
    const FGuid PreviousLord = Registration.LordInstance;
    const bool bPreviouslyReady = Registration.IsReady(Now);
    const bool bAccepted = Registration.AcceptAck(InstanceId, Instance, LordInstance, Sequence, Now);
    if (bAccepted)
    {
        FScopeLock FailureLock(&ReadinessFailureMutex);
        IncompatibleLordPackets = 0;
    }
    if (IsTsRepAcceptanceRouterEvidenceEnabled() &&
        (!bAccepted || PreviousLord != LordInstance || !bPreviouslyReady))
    {
        UE_LOG(LogTsRepRouter, Display,
            TEXT("TsRep.Acceptance.RouterIdentity phase=%s ds_port=%u ds_instance=%s lord_instance=%s previous_lord=%s sequence=%llu ready=%u pid=%u"),
            bAccepted ? TEXT("registration_ack") : TEXT("registration_reject"),
            DSPort, *InstanceId.ToString(EGuidFormats::Digits),
            *LordInstance.ToString(EGuidFormats::Digits),
            *PreviousLord.ToString(EGuidFormats::Digits), Sequence,
            bAccepted && Registration.IsReady(Now) ? 1u : 0u,
            FPlatformProcess::GetCurrentProcessId());
    }
    return bAccepted;
}

void FTsRepRouterRunnable::Stop()
{
	{
		FScopeLock AdmissionLock(&ProducerAdmissionMutex);
		bAcceptingMessages = false;
	}
	bRunning.AtomicSet(false);
	RouterWake->Trigger();
}

bool FTsRepRouterRunnable::Init()
{
	bRunning.AtomicSet(true);
	bLord.AtomicSet(false);
	{
		FScopeLock AdmissionLock(&ProducerAdmissionMutex);
		bAcceptingMessages = true;
	}

	return true;
}

FSocket* FTsRepRouterRunnable::CreateLordRouterSocket(const uint16 Port, FString* OutError)
{
	// Binding is the cross-process Lord election. Do not enable reuse: on Linux,
	// AsReusable enables SO_REUSEPORT as well as SO_REUSEADDR, allowing multiple
	// Lords with separate SlaveInfos tables to receive different client flows.
	// Closing the socket releases ownership so a waiting slave can take over.
    return TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv6,Port,true,
        TS_REP_MAX_BUFFER_SIZE_CS*1024,TS_REP_MAX_BUFFER_SIZE*1024,OutError);
}

void FTsRepRouterRunnable::LordInitRouterSocket()
{
	if (RouterReceivingSocket)
	{
		return;
	}
	const double Now = FPlatformTime::Seconds();
	if (Now < NextLordBindAttemptSeconds) return;
	RouterReceiveBuffer.SetNumUninitialized(kMaxUDPPacketSize, EAllowShrinking::No);
	RouterSenderAddress = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr(FNetworkProtocolTypes::IPv6);
	FString BindError;
	RouterReceivingSocket = CreateLordRouterSocket(TS_REP_ROUTER_PORT, &BindError);
	if (!RouterReceivingSocket)
	{
		bLord.AtomicSet(false);
		FScopeLock Lock(&ReadinessFailureMutex);
		++ConsecutiveLordBindFailures;
		const int32 ErrorOffset = BindError.Find(TEXT("socket_error="));
		LastBindSocketError = ErrorOffset == INDEX_NONE ? 0 : FCString::Atoi(*BindError.Mid(ErrorOffset + 13));
		if (ConsecutiveLordBindFailures == 1 || Now - LastLordBindFailureLogSeconds >= 10.0)
		{
			LastLordBindFailureLogSeconds = Now;
			const TArray<FTsRepPortOwner> Owners = TsRepPortOwner::FindUdpOwners(TS_REP_ROUTER_PORT);
			LastPortOwner = Owners.IsEmpty() ? FTsRepPortOwner() : Owners[0];
			bForeignPortOwner = !Owners.IsEmpty();
			for (const FTsRepPortOwner& Owner : Owners)
			{
				if (Owner.bIPv6 && TsRepPortOwner::IsCurrentServerImage(Owner.ImageName)) bForeignPortOwner = false;
				UE_LOG(LogTsRepRouter, Warning,
					TEXT("[RouterElection] Port owner port=%u holder_pid=%u holder_exe='%s' holder_family=%s holder_addr=%s holder_path='%s'"),
					TS_REP_ROUTER_PORT, Owner.Pid, *Owner.ImageName, Owner.bIPv6 ? TEXT("ipv6") : TEXT("ipv4"), *Owner.Address, *Owner.ImagePath);
			}
			UE_LOG(LogTsRepRouter, Warning,
				TEXT("[RouterElection] Lord bind failed port=%u attempts=%llu error='%s' holder_pid=%u holder_exe='%s' holder_family=%s holder_addr=%s"),
				TS_REP_ROUTER_PORT, ConsecutiveLordBindFailures, *BindError, LastPortOwner.Pid, *LastPortOwner.ImageName,
				LastPortOwner.bIPv6 ? TEXT("ipv6") : TEXT("ipv4"), *LastPortOwner.Address);
		}
		// Keep normal 10 ms election when the same server executable owns the dual-stack socket.
		NextLordBindAttemptSeconds = Now + (bForeignPortOwner && ConsecutiveLordBindFailures >= 5 ? 0.25 : 0.0);
		return;
	}
	{
		FScopeLock Lock(&ReadinessFailureMutex);
		ConsecutiveLordBindFailures = 0;
		LastBindSocketError = 0;
		LastPortOwner = FTsRepPortOwner();
		bForeignPortOwner = false;
		NextLordBindAttemptSeconds = 0;
	}
	bLord.AtomicSet(true);
	UE_LOG(LogTsRepRouter, Log, TEXT("[RouterElection] Acquired exclusive Lord socket port=%u pid=%u dsPort=%u."),
		TS_REP_ROUTER_PORT, FPlatformProcess::GetCurrentProcessId(), DSPort);
    if (IsTsRepAcceptanceRouterEvidenceEnabled())
    {
        UE_LOG(LogTsRepRouter, Display,
            TEXT("TsRep.Acceptance.RouterIdentity phase=lord_acquired ds_port=%u ds_instance=%s lord_instance=%s pid=%u router_port=%u"),
            DSPort, *InstanceId.ToString(EGuidFormats::Digits),
            *InstanceId.ToString(EGuidFormats::Digits),
            FPlatformProcess::GetCurrentProcessId(), TS_REP_ROUTER_PORT);
    }
}

void FTsRepRouterRunnable::SlaveInitRouterSocket(const uint16 InDSPort, const uint16 InTsRepPort,
    FTsRepRunnable* InMainWorker)
{
	// Create UDP Socket.
    SlaveSendingSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4,0,false,
        TS_REP_MAX_BUFFER_SIZE_CS,TS_REP_MAX_BUFFER_SIZE * 1024);
	DSPort = InDSPort;
	TsRepPort = InTsRepPort;
	MainWorker = InMainWorker;
	LocalSourcePort = SlaveSendingSocket ? static_cast<uint16>(SlaveSendingSocket->GetPortNo()) : 0;
	LordRouterAddress = FIPv4Endpoint(FIPv4Address::InternalLoopback, TS_REP_ROUTER_PORT).ToInternetAddr();
	UniversalTransferWriter.Reserve(kMaxUDPPacketSize);
	bSlaveSocketInitialized.Store(SlaveSendingSocket != nullptr);
	RouterWake->Trigger();
    if (IsTsRepAcceptanceRouterEvidenceEnabled())
    {
        UE_LOG(LogTsRepRouter, Display,
            TEXT("TsRep.Acceptance.RouterIdentity phase=slave_init ds_port=%u ds_instance=%s pid=%u router_port=%u"),
            DSPort, *InstanceId.ToString(EGuidFormats::Digits),
            FPlatformProcess::GetCurrentProcessId(), TS_REP_ROUTER_PORT);
    }
}

void FTsRepRouterRunnable::PushPortToLord(const uint16 InDSPort, const uint16 InSlavePort, const uint16 InNumClients)
{
	FScopeLock AdmissionLock(&ProducerAdmissionMutex);
	if (!bAcceptingMessages)
	{
		return;
	}
	PendingToSentLordPortList.Push( new FSlaveToLordPort { InDSPort, InSlavePort, InNumClients });
}

bool FTsRepRouterRunnable::PushUniversalDataToLord(TUniquePtr<FServerSideUniversalData> InUniversalData)
{
	return PushUniversalDataBatchToLord(&InUniversalData, 1) == 1;
}

int32 FTsRepRouterRunnable::PushUniversalDataBatchToLord(
	TUniquePtr<FServerSideUniversalData>* InUniversalData,
	const int32 TransferCount)
{
	if (!InUniversalData || TransferCount <= 0)
	{
		return 0;
	}

	constexpr SIZE_T MaxSinglePayloadBytes =
        TsRepRouterProtocol::MaxUniversalRecordBytes - TsRepWireCompat::UniversalRecordHeaderBytes;

	int32 AcceptedMessages = 0;
	uint64 AcceptedPayloadBytes = 0;
	int32 DroppedMessages = 0;
	uint64 DroppedPayloadBytes = 0;
	int32 InvalidDrops = 0;
	int32 ClosedDrops = 0;
	int32 MessageLimitDrops = 0;
	int32 ByteLimitDrops = 0;
	int32 OversizedDrops = 0;
	int32 QueueDepth = 0;
	int64 QueuePayloadBytes = 0;

	// Keep rejected ownership alive until after both locks are released. Accepted entries Release()
	// directly into the FIFO; every caller entry is null on return in either case.
	TArray<
		TUniquePtr<FServerSideUniversalData>,
		TInlineAllocator<TsRepRouterQueuePolicy::UniversalHandoffBatchMaxMessages>> RejectedTransfers;
	RejectedTransfers.Reserve(FMath::Min(
		TransferCount,
		TsRepRouterQueuePolicy::UniversalHandoffBatchMaxMessages));

	auto AddDroppedTransfer = [&](TUniquePtr<FServerSideUniversalData>& Transfer)
	{
		const SIZE_T PayloadBytes = Transfer ? Transfer->DataSize : 0;
		++DroppedMessages;
		DroppedPayloadBytes += static_cast<uint64>(FMath::Min<SIZE_T>(PayloadBytes, MAX_uint32));
		RejectedTransfers.Add(MoveTemp(Transfer));
	};

	// Invalid ownership/payload combinations were rejected before taking the admission lock in the
	// single-item path. Preserve that classification even when shutdown has already closed admission.
	for (int32 TransferIndex = 0; TransferIndex < TransferCount; ++TransferIndex)
	{
		TUniquePtr<FServerSideUniversalData>& Transfer = InUniversalData[TransferIndex];
		if (!Transfer || (Transfer->DataSize > 0 && !Transfer->Data))
		{
			AddDroppedTransfer(Transfer);
			++InvalidDrops;
		}
	}

	{
		// Stop closes admission under the same lock. It therefore cannot drain the FIFO between this
		// batch's first and last push, and the entire bounded ownership chunk races shutdown as one unit.
		FScopeLock AdmissionLock(&ProducerAdmissionMutex);
		if (!bAcceptingMessages)
		{
			for (int32 TransferIndex = 0; TransferIndex < TransferCount; ++TransferIndex)
			{
				TUniquePtr<FServerSideUniversalData>& Transfer = InUniversalData[TransferIndex];
				if (Transfer)
				{
					AddDroppedTransfer(Transfer);
					++ClosedDrops;
				}
			}
		}
		else
		{
			// Queue caps are still evaluated and accounting is updated after every item, so accepting
			// a chunk produces exactly the same prefix/drop decisions as N individual calls.
			FScopeLock QueueStateLock(&UniversalTransferQueueStateMutex);
			for (int32 TransferIndex = 0; TransferIndex < TransferCount; ++TransferIndex)
			{
				TUniquePtr<FServerSideUniversalData>& Transfer = InUniversalData[TransferIndex];
				if (!Transfer)
				{
					continue;
				}

				const SIZE_T PayloadBytes = Transfer->DataSize;
                if (Transfer->TransferType == RouterTransfer_ClientMessage &&
                    (!Transfer->ClientPeerId.IsValid() || PayloadBytes <= TsRepRouterProtocol::RouteBytes + sizeof(uint8) ||
                     PayloadBytes > TsRepRouterProtocol::RouteBytes + sizeof(uint8) + TsRepRouterProtocol::MaxPublicDatagram))
                {
                    AddDroppedTransfer(Transfer);
                    ++InvalidDrops;
                    continue;
                }
                if (Transfer->ClientPeerId.IsValid())
                {
                    const auto* Peer = UniversalClientQueueUsage.Find(Transfer->ClientPeerId);
                    if (!TsRepClientFlowControl::CanAdmit(Peer ? Peer->Items : 0, Peer ? Peer->Bytes : 0, PayloadBytes,
                        FMath::Max(1, CVarClientQueueItemsPerPeer.GetValueOnAnyThread()),
                        FMath::Max(static_cast<int32>(kMaxUDPPacketSize), CVarClientQueueBytesPerPeer.GetValueOnAnyThread())))
                    {
                        AddDroppedTransfer(Transfer);
                        ++ByteLimitDrops;
                        INC_DWORD_STAT(STAT_TsRepRouter_ClientPeerQueueDrops);
                        continue;
                    }
                }
				const TsRepRouterQueuePolicy::EUniversalQueueAdmission Admission =
					TsRepRouterQueuePolicy::EvaluateUniversalQueueAdmission(
						PendingUniversalTransferCount,
						PendingUniversalTransferPayloadBytes,
						PayloadBytes,
						GUniversalTransferMaxQueuedMessages,
						GUniversalTransferMaxQueuedPayloadBytes,
						MaxSinglePayloadBytes);
				if (Admission != TsRepRouterQueuePolicy::EUniversalQueueAdmission::Accepted)
				{
					AddDroppedTransfer(Transfer);
					switch (Admission)
					{
					case TsRepRouterQueuePolicy::EUniversalQueueAdmission::MessageLimit:
						++MessageLimitDrops;
						break;
					case TsRepRouterQueuePolicy::EUniversalQueueAdmission::ByteLimit:
						++ByteLimitDrops;
						break;
					case TsRepRouterQueuePolicy::EUniversalQueueAdmission::Oversized:
						++OversizedDrops;
						break;
					default:
						break;
					}
					continue;
				}

                if (Transfer->ClientPeerId.IsValid())
                {
                    auto& Peer = UniversalClientQueueUsage.FindOrAdd(Transfer->ClientPeerId);
                    ++Peer.Items;
                    Peer.Bytes += PayloadBytes;
                }
				PendingToSentLordUniversalDataList.Push(Transfer.Release());
				++PendingUniversalTransferCount;
				PendingUniversalTransferPayloadBytes += static_cast<int64>(PayloadBytes);
				++AcceptedMessages;
				AcceptedPayloadBytes += static_cast<uint64>(PayloadBytes);
			}
			QueueDepth = PendingUniversalTransferCount;
			QueuePayloadBytes = PendingUniversalTransferPayloadBytes;
		}
	}

	if (AcceptedMessages > 0)
	{
		SET_DWORD_STAT(STAT_TsRepRouter_UniversalQueueDepth, static_cast<uint32>(FMath::Max(QueueDepth, 0)));
		SET_DWORD_STAT(
			STAT_TsRepRouter_UniversalQueuePayloadBytes,
			static_cast<uint32>(FMath::Min<int64>(FMath::Max<int64>(QueuePayloadBytes, 0), MAX_uint32)));
		INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalQueueAcceptedMessages, AcceptedMessages);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalQueueAcceptedPayloadBytes, AcceptedPayloadBytes);
	}
	if (DroppedMessages > 0)
	{
		INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalQueueDroppedMessages, DroppedMessages);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalQueueDroppedPayloadBytes, DroppedPayloadBytes);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalQueueInvalidDrops, InvalidDrops);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalQueueClosedDrops, ClosedDrops);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalQueueMessageLimitDrops, MessageLimitDrops);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalQueueByteLimitDrops, ByteLimitDrops);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalQueueOversizedDrops, OversizedDrops);
	}
	return AcceptedMessages;
}

void FTsRepRouterRunnable::PushLordStatusToSlave(const double InTimeSeconds)
{
	FScopeLock AdmissionLock(&ProducerAdmissionMutex);
	if (!bAcceptingMessages)
	{
		return;
	}
	PendingToSentSlaveLordStatusList.Push( new FServerToSlaveLordStatus { InTimeSeconds });
}

FServerSideUniversalData* FTsRepRouterRunnable::TakeNextUniversalTransfer()
{
	if (!DeferredUniversalTransfers.IsEmpty())
	{
		FServerSideUniversalData* Result = DeferredUniversalTransfers[0];
		DeferredUniversalTransfers.RemoveAt(0, 1, EAllowShrinking::No);
		return Result;
	}
	return PendingToSentLordUniversalDataList.Pop();
}

void FTsRepRouterRunnable::DeferUniversalTransfer(FServerSideUniversalData* Transfer)
{
	if (Transfer)
	{
		DeferredUniversalTransfers.Insert(Transfer, 0);
	}
}

void FTsRepRouterRunnable::ReleaseUniversalTransfers(
	FServerSideUniversalData* const* Transfers,
	const int32 TransferCount)
{
	if (!Transfers || TransferCount <= 0)
	{
		return;
	}

	int32 ReleasedCount = 0;
	int64 ReleasedPayloadBytes = 0;
	for (int32 TransferIndex = 0; TransferIndex < TransferCount; ++TransferIndex)
	{
		if (FServerSideUniversalData* Transfer = Transfers[TransferIndex])
		{
			++ReleasedCount;
			ReleasedPayloadBytes += static_cast<int64>(Transfer->DataSize);
            if (Transfer->ClientPeerId.IsValid())
            {
                FScopeLock StateLock(&UniversalTransferQueueStateMutex);
                if (auto* Peer = UniversalClientQueueUsage.Find(Transfer->ClientPeerId))
                {
                    --Peer->Items;
                    Peer->Bytes -= Transfer->DataSize;
                    if (Peer->Items == 0) UniversalClientQueueUsage.Remove(Transfer->ClientPeerId);
                }
            }
			delete Transfer;
		}
	}

	int32 QueueDepth = 0;
	int64 QueuePayloadBytes = 0;
	{
		FScopeLock QueueStateLock(&UniversalTransferQueueStateMutex);
		PendingUniversalTransferCount = FMath::Max(PendingUniversalTransferCount - ReleasedCount, 0);
		PendingUniversalTransferPayloadBytes =
			FMath::Max<int64>(PendingUniversalTransferPayloadBytes - ReleasedPayloadBytes, 0);
		QueueDepth = PendingUniversalTransferCount;
		QueuePayloadBytes = PendingUniversalTransferPayloadBytes;
	}

	SET_DWORD_STAT(STAT_TsRepRouter_UniversalQueueDepth, static_cast<uint32>(QueueDepth));
	SET_DWORD_STAT(
		STAT_TsRepRouter_UniversalQueuePayloadBytes,
		static_cast<uint32>(FMath::Min<int64>(QueuePayloadBytes, MAX_uint32)));
}

void FTsRepRouterRunnable::GetUniversalTransferQueueState(
	int32& OutCount,
	int64& OutPayloadBytes)
{
	FScopeLock QueueStateLock(&UniversalTransferQueueStateMutex);
	OutCount = PendingUniversalTransferCount;
	OutPayloadBytes = PendingUniversalTransferPayloadBytes;
}

void FTsRepRouterRunnable::PushMessageToClient(const FTsRepRouterRoute& InPlayerUniqueId, const uint8 InPriority, TArray<uint8>&& InData)
{
    PushMessageToClient(InPlayerUniqueId, InPriority, InData.GetData(), InData.Num());
}

void FTsRepRouterRunnable::PushMessageToClient(const FTsRepRouterRoute& InPlayerUniqueId, const uint8 TaggedPriority, const void* Data, const SIZE_T PayloadBytes)
{
    if (!InPlayerUniqueId.IsValid() || PayloadBytes>TsRepRouterProtocol::MaxPublicDatagram) return;
    const uint8 InPriority = TsRepClientFlowControl::BasePriority(TaggedPriority);
    const bool bRecovery = TsRepClientFlowControl::IsRecovery(TaggedPriority);
	const bool bHighPriority = InPriority == HIGH_PRIORITY ||
		(GMiddlePriorityAsHighPriority && InPriority == MIDDLE_PRIORITY);
	const int32 SendBufferSize = bHighPriority
		? GSendBufferSizeHighPriority
		: GSendBufferSizeLowPriority;

	FScopeLock AdmissionLock(&ProducerAdmissionMutex);
	if (!bAcceptingMessages)
	{
		INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueAdmissionDrops);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_ClientQueueAdmissionDroppedBytes, PayloadBytes);
		INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueClosedDrops);
		return;
	}

	const FClientQueueUsage* Usage = ClientQueueUsage.Find(InPlayerUniqueId);
    if (!Data || TsRepRouterQueuePolicy::EvaluateClientQueueAdmission(
        Usage ? Usage->Items : 0, Usage ? Usage->Bytes : 0, PayloadBytes,
        FMath::Max(1, CVarClientQueueItemsPerPeer.GetValueOnAnyThread()),
        FMath::Max(SendBufferSize, CVarClientQueueBytesPerPeer.GetValueOnAnyThread()), SendBufferSize)
        != TsRepRouterQueuePolicy::EClientQueueAdmission::Accepted)
    {
        INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueAdmissionDrops);
        INC_DWORD_STAT_BY(STAT_TsRepRouter_ClientQueueAdmissionDroppedBytes, PayloadBytes);
        INC_DWORD_STAT(STAT_TsRepRouter_ClientPeerQueueDrops);
        return;
    }

	const TsRepRouterQueuePolicy::EClientQueueAdmission Admission =
		TsRepRouterQueuePolicy::EvaluatePriorityClientQueueAdmission(
			PendingClientMessageCount.Load(),
			PendingClientMessageBytes.Load(),
			PayloadBytes,
			GClientMaxQueuedMessages,
			GClientMaxQueuedPayloadBytes,
			SendBufferSize,
			bHighPriority,
			GClientHighPriorityReservedQueueMessages,
			GClientHighPriorityReservedQueuePayloadBytes);
	if (Admission != TsRepRouterQueuePolicy::EClientQueueAdmission::Accepted)
	{
		INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueAdmissionDrops);
		INC_DWORD_STAT_BY(STAT_TsRepRouter_ClientQueueAdmissionDroppedBytes, PayloadBytes);
		switch (Admission)
		{
		case TsRepRouterQueuePolicy::EClientQueueAdmission::MessageLimit:
			INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueMessageLimitDrops);
			break;
		case TsRepRouterQueuePolicy::EClientQueueAdmission::ByteLimit:
			INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueByteLimitDrops);
			break;
		case TsRepRouterQueuePolicy::EClientQueueAdmission::HighPriorityMessageReservation:
			INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueMessageLimitDrops);
			INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueLowPriorityMessageReservationDrops);
			break;
		case TsRepRouterQueuePolicy::EClientQueueAdmission::HighPriorityByteReservation:
			INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueByteLimitDrops);
			INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueLowPriorityByteReservationDrops);
			break;
		case TsRepRouterQueuePolicy::EClientQueueAdmission::InvalidPayload:
			INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueInvalidPayloadDrops);
			break;
		default:
			break;
		}
		return;
	}

	++PendingClientMessageCount;
	PendingClientMessageBytes += static_cast<int64>(PayloadBytes);
    FClientQueueUsage& AcceptedUsage = ClientQueueUsage.FindOrAdd(InPlayerUniqueId);
    ++AcceptedUsage.Items;
    AcceptedUsage.Bytes += PayloadBytes;
    TArray<uint8> InData;
    InData.Append(static_cast<const uint8*>(Data), static_cast<int32>(PayloadBytes));
    const double AddedTime = FPlatformTime::Seconds();
	INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueAcceptedMessages);
	INC_DWORD_STAT_BY(STAT_TsRepRouter_ClientQueueAcceptedPayloadBytes, PayloadBytes);
	if (bHighPriority)
	{
		PendingMessageToClientList_HighPriority.Push(new FMessageToClient{ InPlayerUniqueId, MoveTemp(InData), AddedTime, bRecovery });
	}
	else if (InPriority == LOW_PRIORITY)
	{
		PendingMessageToClientList_LowPriority.Push(new FMessageToClient{ InPlayerUniqueId, MoveTemp(InData), AddedTime, bRecovery });
	}
	else
	{
		PendingMessageToClientList_MiddlePriority.Push(new FMessageToClient{ InPlayerUniqueId, MoveTemp(InData), AddedTime, bRecovery });
	}
}

uint16 FTsRepRouterRunnable::GetNumClientsAccumulated() const
{
	int32 Count = 0;
	for (auto& Itr : SlaveInfos)
	{
		Count += Itr.Value.NumClients;
	}
	return Count;
}

bool FTsRepRouterRunnable::IsLordAlive() const
{
	return RouterReceivingSocket != nullptr || FPlatformTime::Seconds() - LordActiveTimeSeconds <= GLordActiveTolerantTime;
}

bool FTsRepRouterRunnable::IsOkToCheckLord() const
{
	return SlaveCreatedTimeSeconds > 0.0f &&
		FPlatformTime::Seconds() - SlaveCreatedTimeSeconds > GSlaveCheckLordStatusDeltaTime;
}

FCriticalSection FTsRepRouter::ThreadLifecycleMutex;
bool FTsRepRouter::bShuttingDown = false;
TAtomic<FTsRepRouterRunnable*> FTsRepRouter::PublishedRouterRunnable{ nullptr };
TUniquePtr<FTsRepRouterRunnable> FTsRepRouter::TsRepRouterRunnable;
TUniquePtr<FRunnableThread> FTsRepRouter::TsRepRouterThread;

FTsRepRouterRunnable* FTsRepRouter::GetTsRouterThread()
{
    check(IsRunningDedicatedServer());

    if (FTsRepRouterRunnable* PublishedRunnable = PublishedRouterRunnable.Load())
    {
        return PublishedRunnable;
    }

    FScopeLock LifecycleLock(&ThreadLifecycleMutex);
    // StopAndJoin can publish the closed sink while this caller waits for the lifecycle lock.
    // Recheck before bShuttingDown so legacy callers that immediately dereference never see null.
    if (FTsRepRouterRunnable* PublishedRunnable = PublishedRouterRunnable.Load())
    {
        return PublishedRunnable;
    }
    if (bShuttingDown)
    {
        return nullptr;
    }

    if (!TsRepRouterRunnable)
    {
        TsRepRouterRunnable = MakeUnique<FTsRepRouterRunnable>();
        const FString ThreadName = TEXT("TsRepRouter Worker Thread");
        TsRepRouterThread.Reset(FRunnableThread::Create(
            TsRepRouterRunnable.Get(),
            *ThreadName,
            ROUTER_THREAD_STACK_SIZE,
            TPri_Normal,
            FPlatformAffinity::GetPoolThreadMask()
        ));
        if (!TsRepRouterThread)
        {
            UE_LOG(LogTsRepRouter, Error, TEXT("Failed to create TsRepRouter worker thread"));
            TsRepRouterRunnable.Reset();
            return nullptr;
        }

        PublishedRouterRunnable.Store(TsRepRouterRunnable.Get());
    }

    return TsRepRouterRunnable.Get();
}

void FTsRepRouter::StopAndJoin()
{
    FScopeLock LifecycleLock(&ThreadLifecycleMutex);
    bShuttingDown = true;

    // A stopped sink keeps legacy raw-pointer producer call sites valid while their owning
    // replication threads unwind. It deliberately has no worker thread and never accepts data.
    if (!TsRepRouterRunnable && IsRunningDedicatedServer())
    {
        TsRepRouterRunnable = MakeUnique<FTsRepRouterRunnable>();
        PublishedRouterRunnable.Store(TsRepRouterRunnable.Get());
    }

    if (TsRepRouterRunnable)
    {
        TsRepRouterRunnable->Stop();
    }
    if (TsRepRouterThread)
    {
        TsRepRouterThread->WaitForCompletion();
        TsRepRouterThread.Reset();
    }
}

void FTsRepRouter::FinalizeShutdown()
{
    FinalizeShutdownInternal(false);
}

void FTsRepRouter::FinalizeShutdownForRestart()
{
    FinalizeShutdownInternal(true);
}

void FTsRepRouter::FinalizeShutdownInternal(const bool bAllowRestart)
{
    FScopeLock LifecycleLock(&ThreadLifecycleMutex);
    checkf(bShuttingDown && !TsRepRouterThread,
        TEXT("FinalizeShutdown requires StopAndJoin and quiesced external producers"));
    PublishedRouterRunnable.Store(nullptr);
    TsRepRouterRunnable.Reset();
    bShuttingDown = !bAllowRestart;
}

void FTsRepRouterRunnable::LordTick()
{
    SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick)
    if (!RouterReceivingSocket || !RouterSenderAddress.IsValid() || RouterReceiveBuffer.IsEmpty())
    {
        return;
    }

    int32 BytesReceived = 0;
    int32 BytesReceivedAccumulated = 0;
    int32 PacketsReceived = 0;
    bool bHitTimeBudget = false;
    const double StartTimeSeconds = FPlatformTime::Seconds();
    const int32 MaxPacketsThisTick = FMath::Max(1, GLordMaxPacketsPerTick - LocalRelayPackets);

    while (PacketsReceived < MaxPacketsThisTick)
    {
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_RecvLoop)

        bool bReceived = false;
        {
            SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_RecvFrom)
            bReceived = RouterReceivingSocket->RecvFrom(
                RouterReceiveBuffer.GetData(),
                RouterReceiveBuffer.Num(),
                BytesReceived,
                *RouterSenderAddress);
        }
        if (!bReceived)
        {
            break;
        }
        ++PacketsReceived;
        if (BytesReceived > 0)
        {
            BytesReceivedAccumulated += BytesReceived;
            {
                SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_Dispatch)

                uint8* ActualData = RouterReceiveBuffer.GetData();
                const int32 ActualCount = BytesReceived;

        FTsRepEndpointKey SourceEndpoint;
        if (!FTsRepEndpointKey::FromInternetAddr(*RouterSenderAddress, SourceEndpoint, true)) continue;
        FTsRepReader Reader(ActualData, ActualCount, false);
        ERouterMsgType RouterMsgType;
        Reader << RouterMsgType;
        // A C2S datagram from a CRC-enabled client sets the high bit of the RouterMsgType byte
        // (TSREP_ROUTERMSG_HASCRC_FLAG) to signal a 2-byte CRC16 trailer. The router does NOT verify
        // the CRC; it only forwards the original bytes to the slave DS (TransferData copies InData
        // verbatim, flag bit + trailer intact, so the DS can verify). Mask the bit off HERE so this
        // dispatch switch still matches the real kind. Masking is a no-op for un-flagged datagrams
        // (intra-cluster Slave->Lord messages, or an old client with CRC off).
        RouterMsgType = static_cast<ERouterMsgType>(static_cast<uint8>(RouterMsgType) & TSREP_ROUTERMSG_KIND_MASK);

                // Process message based on type
                ProcessRouterMessage(RouterMsgType, Reader, SourceEndpoint, ActualData, ActualCount);
            }
        }
        else
        {
            INC_DWORD_STAT(STAT_TsRepRouter_ReceiveEmptyPackets);
        }

        // Dispatch is the expensive part of this loop. Check after every datagram so one costly
        // packet cannot hide behind a 64-packet sampling interval.
        if (GLordReceiveDataLoopLimitation > 0.0f &&
            FPlatformTime::Seconds() - StartTimeSeconds + LocalRelaySeconds >= GLordReceiveDataLoopLimitation)
        {
            bHitTimeBudget = true;
            break;
        }
    }

    if (bWakeMainAfterReceive)
    {
        bWakeMainAfterReceive = false;
        if (MainWorker && bRunning) MainWorker->WakeForNetwork();
    }
    const double ElapsedSeconds = FPlatformTime::Seconds() - StartTimeSeconds;
    const uint32 ElapsedMicroseconds = static_cast<uint32>(FMath::Clamp<int64>(
        FMath::RoundToInt64(ElapsedSeconds * 1000000.0), 0, MAX_uint32));
    uint32 PendingDataSize = 0;
    const bool bStoppedAtPacketLimit = PacketsReceived >= MaxPacketsThisTick;
    const bool bHasPendingData = (bHitTimeBudget || bStoppedAtPacketLimit)
        && RouterReceivingSocket->HasPendingData(PendingDataSize);
    const bool bHitPacketBudget = bStoppedAtPacketLimit && bHasPendingData;
    const bool bBudgetExit = bHitTimeBudget || bHitPacketBudget;
    INC_DWORD_STAT_BY(STAT_TsRepRouter_ReceivePackets, PacketsReceived);
    INC_DWORD_STAT_BY(STAT_TsRepRouter_ReceiveBytes, BytesReceivedAccumulated);
    SET_DWORD_STAT(STAT_TsRepRouter_ReceivePacketsPerTick, PacketsReceived);
    SET_DWORD_STAT(STAT_TsRepRouter_ReceiveBytesPerTick, BytesReceivedAccumulated);
    SET_DWORD_STAT(STAT_TsRepRouter_ReceiveBudgetElapsedMicroseconds, ElapsedMicroseconds);
    SET_DWORD_STAT(STAT_TsRepRouter_ReceivePendingDatagramBytesAtBudgetExit, bBudgetExit ? PendingDataSize : 0);
    const uint32 OverrunMicroseconds = GLordReceiveDataLoopLimitation > 0.0f
        ? static_cast<uint32>(FMath::Clamp<int64>(
            FMath::RoundToInt64(FMath::Max(0.0, ElapsedSeconds - GLordReceiveDataLoopLimitation) * 1000000.0),
            0,
            MAX_uint32))
        : 0;
    SET_DWORD_STAT(STAT_TsRepRouter_ReceiveBudgetOverrunMicroseconds, OverrunMicroseconds);
    if (bHitTimeBudget)
    {
        INC_DWORD_STAT(STAT_TsRepRouter_ReceiveTimeBudgetExits);
    }
    if (bHitPacketBudget)
    {
        INC_DWORD_STAT(STAT_TsRepRouter_ReceivePacketBudgetExits);
    }
    if (bBudgetExit)
    {
        if (bHasPendingData)
        {
            INC_DWORD_STAT(STAT_TsRepRouter_ReceiveBudgetExitsWithPendingData);
        }
        else
        {
            INC_DWORD_STAT(STAT_TsRepRouter_ReceiveBudgetExitsWithoutPendingData);
        }
    }

    if (bBudgetExit && GRouterBudgetLogIntervalSeconds > 0.0f)
    {
        const double CurrentTimeSeconds = FPlatformTime::Seconds();
        if (CurrentTimeSeconds - LastReceiveBudgetLogTime >= GRouterBudgetLogIntervalSeconds)
        {
            LastReceiveBudgetLogTime = CurrentTimeSeconds;
            UE_LOG(LogTsRepRouter, Warning,
                TEXT("Lord receive budget reached after %.3f ms: packets=%d, bytes=%d, timeBudget=%s, packetBudget=%s, pending=%s, nextDatagramBytes=%u, overrunUs=%u."),
                (CurrentTimeSeconds - StartTimeSeconds) * 1000.0,
                PacketsReceived,
                BytesReceivedAccumulated,
                bHitTimeBudget ? TEXT("true") : TEXT("false"),
                bHitPacketBudget ? TEXT("true") : TEXT("false"),
                bHasPendingData ? TEXT("true") : TEXT("false"),
                PendingDataSize,
                OverrunMicroseconds);
        }
    }
}

void FTsRepRouterRunnable::ProcessRouterMessage(ERouterMsgType RouterMsgType, FTsRepReader& Reader, const FTsRepEndpointKey& Endpoint, const void* Data, int32 BytesReceived)
{
    // Classification lives in TsRepWireCompat so it can be unit-tested without a socket. Lord->Slave
    // kinds arriving HERE mean the sender is neither a slave nor a client, so they classify as Drop
    // alongside unknown kinds. RouterMsg_UniversalTravelFailedAlert previously hit a bare check(0)
    // on this path, which a single spoofable UDP byte could use to take a non-Shipping DS down.
    switch (TsRepWireCompat::ClassifyRouterMsgType(RouterMsgType))
    {
    case TsRepWireCompat::ERouterDispatch::SlaveMessage:
        {
            if (!TsRepWireCompat::IsAllowedSlaveSource(Endpoint))
            {
                ReportDroppedRouterDatagram(RouterMsgType, Endpoint, BytesReceived);
                break;
            }
            ProcessSlaveMessage(RouterMsgType, Reader, static_cast<SIZE_T>(BytesReceived),Endpoint.Port);
            break;
        }
    case TsRepWireCompat::ERouterDispatch::ClientMessage:
        {
            TsRepWireCompat::FValidatedClientDatagram ValidatedMessage;
            if (!TsRepWireCompat::ValidateClientDatagram(
                Data,
                static_cast<SIZE_T>(BytesReceived),
                GIsWaterMarkEnabled,
                ValidatedMessage))
            {
                ReportDroppedRouterDatagram(RouterMsgType, Endpoint, BytesReceived);
                break;
            }
            if (IsTsRepAcceptanceRouterEvidenceEnabled() && ValidatedMessage.WireSessionId != 0)
            {
                const FLordSideSlaveInfo* Target = SlaveInfos.Find(ValidatedMessage.DSPort);
                const FTsRepRouterRoute* Current = Target
                    ? Target->Routes.Find(ValidatedMessage.PlayerId) : nullptr;
                if (Current && Current->WireSessionId != ValidatedMessage.WireSessionId)
                {
                    UE_LOG(LogTsRepRouter, Display,
                        TEXT("TsRep.Acceptance.RouterRoute phase=public_wire_mismatch ds_port=%u ds_instance=%s lord_instance=%s player=%llu observed_wire=%llu current_wire=%llu datagram_hash=%llu"),
                        ValidatedMessage.DSPort,
                        *Target->Instance.ToString(EGuidFormats::Digits),
                        *InstanceId.ToString(EGuidFormats::Digits),
                        ValidatedMessage.PlayerId,
                        ValidatedMessage.WireSessionId,
                        Current->WireSessionId,
                        TsRepAcceptanceDatagramHash(Data, BytesReceived));
                }
            }
            ProcessClientMessage(
                ValidatedMessage.DSPort,
                Endpoint,
                Data,
                BytesReceived);
            break;
        }
    case TsRepWireCompat::ERouterDispatch::Drop:
    default:
        {
            SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_UnknownMsg)
            ReportDroppedRouterDatagram(RouterMsgType, Endpoint, BytesReceived);
            break;
        };
    }
}

// The Lord router socket is bound with BoundToPort(TS_REP_ROUTER_PORT) and NO BoundToAddress, so
// unlike the DS's loopback-bound ServerReceivedSocket it accepts datagrams from ANY host on the
// internet. Port scanners and stray traffic reach it routinely (observed 2026-07-26: type 79 from
// an OVH-hosted scanner). Remote bytes are therefore untrusted INPUT, never a program invariant:
//
//   - ensure/ensureAlways is wrong here. Each firing costs a ~1.8s FPlatformStackWalk::StackWalkAndDump
//     ON THE ROUTER THREAD, which relays every client's traffic, so a single unsolicited packet
//     stalls replication for the whole cluster, and a trickle of them is a cheap remote DoS.
//   - check() is worse still: it takes the process down outright.
//
// Log-and-drop instead, throttled to one line per GRouterDropLogIntervalSeconds so a sustained
// scan cannot flood the log either (the drop itself is always counted, so nothing is hidden).
void FTsRepRouterRunnable::ReportDroppedRouterDatagram(ERouterMsgType RouterMsgType, const FTsRepEndpointKey& Endpoint, int32 BytesReceived)
{
    ++DroppedRouterDatagramCount;
    const double Now = FPlatformTime::Seconds();
    if (GRouterDropLogIntervalSeconds > 0.0f
        && LastDroppedRouterDatagramLogTime > 0.0
        && (Now - LastDroppedRouterDatagramLogTime) < static_cast<double>(GRouterDropLogIntervalSeconds))
    {
        return;
    }
    const uint64 SinceLastLog = DroppedRouterDatagramCount - DroppedRouterDatagramCountAtLastLog;
    LastDroppedRouterDatagramLogTime = Now;
    DroppedRouterDatagramCountAtLastLog = DroppedRouterDatagramCount;
    UE_LOG(LogTsRepRouter, Warning,
        TEXT("%s Dropped unroutable datagram: kind=%d size=%d from %s. ")
        TEXT("%llu dropped since last line, %llu total this session. ")
        TEXT("Unsolicited traffic on the public router port is expected; a sustained rate from one host is a scan."),
        ANSI_TO_TCHAR(__FUNCTION__),
        static_cast<int32>(RouterMsgType),
        BytesReceived,
		*Endpoint.ToString(),
        SinceLastLog,
        DroppedRouterDatagramCount);
}

void FTsRepRouterRunnable::ProcessSlaveMessage(
    const ERouterMsgType RouterMsgType,
    FTsRepReader& Reader,
    const SIZE_T DatagramBytes, const uint16 SourcePort)
{
    SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_SlaveMsg)
    TsRepWireCompat::FValidatedSlaveMessage ValidatedMessage;
    if (!TsRepWireCompat::ValidateSlaveMessagePayload(
        RouterMsgType,
        Reader,
        DatagramBytes,
        ValidatedMessage))
    {
        TsRepIPv6Diagnostics::Record(RouterMsgType == RouterMsg_SlaveHeartbeat ?
            TsRepIPv6Diagnostics::EEvent::RouterRegistrationRejected : TsRepIPv6Diagnostics::EEvent::RouterReadinessFailure,
            TEXT("invalid_slave_capabilities_or_envelope"));
        if (RouterMsgType == RouterMsg_SlaveUniversalDataBatch)
        {
            INC_DWORD_STAT(STAT_TsRepRouter_UniversalBatchMalformedDatagrams);
        }
        return;
    }

    const uint16 OutFromDSPort = ValidatedMessage.DSPort;
    const uint16 OutSlavePort = ValidatedMessage.SlavePort;
    FTsRepReader BodyReader(Reader.GetCurrentData(), Reader.GetSizeLeft(), false);
    BodyReader.Jump(2 * sizeof(uint16)+TsRepRouterProtocol::CapabilityBytes+TsRepRouterProtocol::EnvelopeSelectionBytes);

    FLordSideSlaveInfo* SourceSlaveInfo = nullptr;
    if (RouterMsgType == RouterMsg_SlaveHeartbeat)
    {
        const auto* Existing = SlaveInfos.Find(OutFromDSPort);
        if (!DSBootRegistry.TryRegister(OutFromDSPort,ValidatedMessage.Instance,
            Existing && Existing->IsSlaveAlive(FPlatformTime::Seconds())))
        {
            TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterRegistrationRejected, TEXT("ds_boot_registration"));
            if (IsTsRepAcceptanceRouterEvidenceEnabled())
            {
                UE_LOG(LogTsRepRouter, Display,
                    TEXT("TsRep.Acceptance.RouterIdentity phase=registration_reject reason=ds_boot ds_port=%u ds_instance=%s lord_instance=%s sequence=%llu"),
                    OutFromDSPort, *ValidatedMessage.Instance.ToString(EGuidFormats::Digits),
                    *InstanceId.ToString(EGuidFormats::Digits), ValidatedMessage.RegistrationSequence);
            }
            const double Now = FPlatformTime::Seconds();
            if (Now - LastIncompatibilityLogSeconds >= 5.0)
            {
                LastIncompatibilityLogSeconds = Now;
                UE_LOG(LogTsRepRouter, Warning, TEXT("[RouterProtocol] Rejected DS=%u registration: retired/conflicting process identity or retired-boot limit (%d)."),
                    OutFromDSPort,DSBootRegistry.RetiredBoots.Num());
            }
            return;
        }
    }
    // Only a versioned registration may create or replace a DS boot. Data cannot register itself.
    if (RouterMsgType!=RouterMsg_SlaveHeartbeat)
    {
        const auto* Registered=SlaveInfos.Find(OutFromDSPort);
        if (ValidatedMessage.LordInstance != InstanceId || !Registered || Registered->Instance!=ValidatedMessage.Instance ||
            Registered->SlavePort!=OutSlavePort || Registered->SourcePort!=SourcePort ||
            !Registered->IsSlaveAlive(FPlatformTime::Seconds()))
        {
            TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterReadinessFailure, TEXT("slave_data_before_registration"));
            return;
        }
    }
    bool bNewRegistrationLease = false;
    if (FLordSideSlaveInfo* ExistingSlaveInfo = SlaveInfos.Find(OutFromDSPort))
    {
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_SlaveMsg_Update)
        SourceSlaveInfo = ExistingSlaveInfo;
        if (SourceSlaveInfo->SlavePort != OutSlavePort || SourceSlaveInfo->Instance!=ValidatedMessage.Instance ||
            SourceSlaveInfo->SourcePort != SourcePort)
        {
            // A delayed predecessor registration cannot replace a live successor at the same
            // DSPort. A legitimate new process waits for the predecessor's bounded lease.
            if (SourceSlaveInfo->IsSlaveAlive(FPlatformTime::Seconds()))
            {
                TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterRegistrationRejected, TEXT("registered_socket_owner_changed"));
                if (IsTsRepAcceptanceRouterEvidenceEnabled() && RouterMsgType == RouterMsg_SlaveHeartbeat)
                {
                    UE_LOG(LogTsRepRouter, Display,
                        TEXT("TsRep.Acceptance.RouterIdentity phase=registration_reject reason=live_owner ds_port=%u ds_instance=%s lord_instance=%s sequence=%llu"),
                        OutFromDSPort, *ValidatedMessage.Instance.ToString(EGuidFormats::Digits),
                        *InstanceId.ToString(EGuidFormats::Digits), ValidatedMessage.RegistrationSequence);
                }
                return;
            }
            SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_SlaveMsg_Update_Destroy)
            SourceSlaveInfo->Destroy();
            SourceSlaveInfo = nullptr;
        }
        else
        {
            if (RouterMsgType == RouterMsg_SlaveHeartbeat &&
                ValidatedMessage.RegistrationSequence <= SourceSlaveInfo->RegistrationSequence)
            {
                TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterRegistrationRejected, TEXT("stale_registration_sequence"));
                if (IsTsRepAcceptanceRouterEvidenceEnabled())
                {
                    UE_LOG(LogTsRepRouter, Display,
                        TEXT("TsRep.Acceptance.RouterIdentity phase=registration_reject reason=stale_sequence ds_port=%u ds_instance=%s lord_instance=%s sequence=%llu"),
                        OutFromDSPort, *ValidatedMessage.Instance.ToString(EGuidFormats::Digits),
                        *InstanceId.ToString(EGuidFormats::Digits), ValidatedMessage.RegistrationSequence);
                }
                return;
            }
            SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_SlaveMsg_Update_Tick)
            if (RouterMsgType == RouterMsg_SlaveHeartbeat &&
                !SourceSlaveInfo->IsSlaveAlive(FPlatformTime::Seconds()))
            {
                bNewRegistrationLease = true;
            }
            SourceSlaveInfo->Tick();
        }
    }
    if (!SourceSlaveInfo)
    {
        bNewRegistrationLease = true;
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_SlaveMsg_Create)
        SourceSlaveInfo = &SlaveInfos.FindOrAdd(OutFromDSPort);
        {
            SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_SlaveMsg_Create_Init)
            SourceSlaveInfo->Init(OutFromDSPort, OutSlavePort);
            SourceSlaveInfo->Instance=ValidatedMessage.Instance;
            SourceSlaveInfo->LordInstance=InstanceId;
            SourceSlaveInfo->SourcePort=SourcePort;
        }
        UE_LOG(LogTsRepThread, Log, TEXT("%s Slave DS[%d] is Added to Lord[%d]."),
           ANSI_TO_TCHAR(__FUNCTION__),
           OutFromDSPort,
           DSPort);
    }

    if (RouterMsgType == RouterMsg_SlaveHeartbeat)
    {
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_SlaveMsg_Heartbeat)
        uint16 NumClients;
        uint64 Sequence = 0;
        BodyReader << Sequence;
        BodyReader << NumClients;
        SourceSlaveInfo->RegistrationSequence = Sequence;
        TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterRegistrationAccepted, TEXT("compatible_slave_registration"));
        SourceSlaveInfo->NumClients = NumClients;
        // A fresh boot explicitly acknowledges version/capability registration before data flows.
        SourceSlaveInfo->SendHeartbeat(RouterReceivingSocket,GetNumClientsAccumulated());
        if (bNewRegistrationLease && IsTsRepAcceptanceRouterEvidenceEnabled())
        {
            UE_LOG(LogTsRepRouter, Display,
                TEXT("TsRep.Acceptance.RouterIdentity phase=registration_accept ds_port=%u ds_instance=%s lord_instance=%s sequence=%llu"),
                OutFromDSPort, *ValidatedMessage.Instance.ToString(EGuidFormats::Digits),
                *InstanceId.ToString(EGuidFormats::Digits), Sequence);
        }
    }
    else if (RouterMsgType == RouterMsg_SlaveUniversalData)
    {
        ProcessSlaveUniversalData(BodyReader, OutFromDSPort, SourceSlaveInfo);
    }
    else if (RouterMsgType == RouterMsg_SlaveUniversalDataBatch)
    {
        ProcessSlaveUniversalDataBatch(
            BodyReader,
            OutFromDSPort,
            SourceSlaveInfo,
            ValidatedMessage.BatchRecordCount);
    }
}

void FTsRepRouterRunnable::ProcessSlaveUniversalData(FTsRepReader& Reader, uint16 OutFromDSPort, FLordSideSlaveInfo* SourceSlaveInfo)
{
    const SIZE_T DataSizeLeft = Reader.GetSizeLeft();
    constexpr SIZE_T UniversalRecordHeaderSize = sizeof(ERouterTransferDataType) + sizeof(uint16) + sizeof(NETWORK_GUID_TYPE_OVERRIDE);
    if (DataSizeLeft < UniversalRecordHeaderSize || OutFromDSPort <= 0)
    {
        return;
    }

    SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_SlaveMsg_UniversalData)

    // The receive buffer stays valid until this dispatch returns. Downstream paths either send
    // synchronously or copy into their own queues, so parsing it in place avoids one copy per record.
    void* DataBlock = Reader.GetCurrentData();
    FTsRepReader CheckTsRepReader(DataBlock, DataSizeLeft, false);
    ERouterTransferDataType TransferType;
    CheckTsRepReader << TransferType;
    uint16 ToDSPort;
    CheckTsRepReader << ToDSPort;
    FNetworkGUID OutNetGUID;
    CheckTsRepReader << OutNetGUID;
    if (CheckTsRepReader.HasReadError())
    {
        return;
    }

    if (TransferType == RouterTransfer_PlayerTravel)
    {
        ProcessPlayerTravelData(CheckTsRepReader, OutFromDSPort, ToDSPort, SourceSlaveInfo, DataBlock, DataSizeLeft);
    }
    else if (TransferType == RouterTransfer_ClientMessage)
    {
        ProcessClientMessageData(CheckTsRepReader,*SourceSlaveInfo);
    }
}

void FTsRepRouterRunnable::ProcessPlayerTravelData(FTsRepReader& CheckTsRepReader, uint16 OutFromDSPort, uint16 ToDSPort, FLordSideSlaveInfo* SourceSlaveInfo, void* DataBlock, SIZE_T DataSizeLeft)
{
    SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_UniversalData_PlayerTravel)
    uint16 TravelToDSPort;
    CheckTsRepReader << TravelToDSPort;
    uint16 MsgId;
    CheckTsRepReader << MsgId;
    if (CheckTsRepReader.HasReadError())
    {
        return;
    }
    const EUniversalTravelStatus UniversalTravelStatus = static_cast<EUniversalTravelStatus>(MsgId);

    FLordSideSlaveInfo* TargetSlaveInfo = OutFromDSPort != ToDSPort
        ? SlaveInfos.Find(ToDSPort)
        : nullptr;
    if (TargetSlaveInfo && TargetSlaveInfo->IsSlaveAlive(FPlatformTime::Seconds()))
    {
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_UniversalData_PlayerTravel_SendUniversalObjectSpecifyData)
        TargetSlaveInfo->SendUniversalObjectSpecifyData(RouterReceivingSocket, OutFromDSPort, DataBlock, DataSizeLeft);
    }
    else
    {
        if (UniversalTravelStatus == UniversalTravel_Pending)
        {
            SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_UniversalData_PlayerTravel_TravelFailed)
            const SIZE_T FailedDataSizeLeft = CheckTsRepReader.GetSizeLeft();
            void* FailedDataBlock = CheckTsRepReader.FetchData();
            SourceSlaveInfo->SendUniversalTravelFailedAlert(RouterReceivingSocket, TravelToDSPort, FailedDataBlock, FailedDataSizeLeft);
            FMemory::Free(FailedDataBlock);
        }
        else
        {
            SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_UniversalData_PlayerTravel_TravelFailedNoParam)
            SourceSlaveInfo->SendUniversalTravelFailedAlert(RouterReceivingSocket, TravelToDSPort, nullptr, 0);
        }
    }
}

void FTsRepRouterRunnable::ProcessClientMessageData(FTsRepReader& CheckTsRepReader, FLordSideSlaveInfo& Slave)
{
    SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_UniversalData_ClientMessage);
    FTsRepRouterRoute PlayerUniqueId;
    if (!TsRepRouterProtocol::ReadRoute(CheckTsRepReader,PlayerUniqueId) ||
        PlayerUniqueId.DSPort!=Slave.DSPort || PlayerUniqueId.DSInstance!=Slave.Instance) return;
    bool bRouteChanged = true;
    if (const auto* Old=Slave.Routes.Find(PlayerUniqueId.PlayerId))
    {
        bRouteChanged = !(*Old == PlayerUniqueId);
        if (!TsRepRouterProtocol::CanReplace(*Old,PlayerUniqueId))
        {
            TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::StaleRouteCommitReject, TEXT("lord_route_replacement"));
            if (Old->PrimarySessionToken == PlayerUniqueId.PrimarySessionToken && Old->EndpointGeneration >= PlayerUniqueId.EndpointGeneration)
                TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::StaleGenerationReject, TEXT("lord_route_replacement"));
            if (IsTsRepAcceptanceRouterEvidenceEnabled())
            {
                UE_LOG(LogTsRepRouter, Display,
                    TEXT("TsRep.Acceptance.RouterRoute phase=route_reject ds_port=%u ds_instance=%s lord_instance=%s player=%llu wire=%llu current_wire=%llu generation=%llu current_generation=%llu"),
                    PlayerUniqueId.DSPort,
                    *PlayerUniqueId.DSInstance.ToString(EGuidFormats::Digits),
                    *InstanceId.ToString(EGuidFormats::Digits),
                    PlayerUniqueId.PlayerId, PlayerUniqueId.WireSessionId,
                    Old->WireSessionId, PlayerUniqueId.EndpointGeneration,
                    Old->EndpointGeneration);
            }
            return;
        }
    }
    else if (Slave.Routes.Num() >= TsRepRouterProtocol::MaxRoutesPerSlave)
    {
        const double Now = FPlatformTime::Seconds();
        if (Now - LastIncompatibilityLogSeconds >= 5.0)
        {
            LastIncompatibilityLogSeconds = Now;
            UE_LOG(LogTsRepRouter, Warning, TEXT("[RouterProtocol] DS=%u route registry reached %d records; rejecting new player identities until that DS registers a new process instance. Existing route replacements remain permitted."),
                Slave.DSPort,TsRepRouterProtocol::MaxRoutesPerSlave);
        }
        return;
    }
    uint8 Priority;
	CheckTsRepReader << Priority;
    if (CheckTsRepReader.HasReadError())
    {
        return;
    }
    const SIZE_T MessageDataSize = CheckTsRepReader.GetSizeLeft();
    if (MessageDataSize == 0 || MessageDataSize > TsRepRouterProtocol::MaxPublicDatagram) return;
    Slave.Routes.Add(PlayerUniqueId.PlayerId,PlayerUniqueId);
    if (bRouteChanged && IsTsRepAcceptanceRouterEvidenceEnabled())
    {
        UE_LOG(LogTsRepRouter, Display,
            TEXT("TsRep.Acceptance.RouterRoute phase=route_publish ds_port=%u ds_instance=%s lord_instance=%s player=%llu wire=%llu generation=%llu primary=%llu"),
            PlayerUniqueId.DSPort,
            *PlayerUniqueId.DSInstance.ToString(EGuidFormats::Digits),
            *InstanceId.ToString(EGuidFormats::Digits),
            PlayerUniqueId.PlayerId, PlayerUniqueId.WireSessionId,
            PlayerUniqueId.EndpointGeneration, PlayerUniqueId.PrimarySessionToken);
    }
    {
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_UniversalData_ClientMessage_Push)
        PushMessageToClient(PlayerUniqueId, Priority, CheckTsRepReader.GetCurrentData(), MessageDataSize);
    }
}

bool FTsRepRouterRunnable::IsLocalSlave(const FLordSideSlaveInfo& Slave) const
{
    if (!bLord || !bRunning || !LocalSourcePort || Slave.DSPort != DSPort || Slave.SlavePort != TsRepPort ||
        Slave.Instance != InstanceId || Slave.LordInstance != InstanceId || Slave.SourcePort != LocalSourcePort)
        return false;
    const FGuid* Boot = DSBootRegistry.CurrentBoots.Find(DSPort);
    if (!Boot || *Boot != InstanceId) return false;
    FScopeLock Lock(&RegistrationMutex);
    const double Now = FPlatformTime::Seconds();
    return Registration.LordInstance == InstanceId && Registration.IsReady(Now) && Slave.IsSlaveAlive(Now);
}

bool FTsRepRouterRunnable::RelayLocalClientTransfer(const FServerSideUniversalData& Transfer)
{
    if (Transfer.TransferType != RouterTransfer_ClientMessage || Transfer.ToDSPort != DSPort ||
        !Transfer.Data || !Transfer.ClientPeerId.IsValid()) return false;
    FLordSideSlaveInfo* Slave = SlaveInfos.Find(DSPort);
    if (!Slave || !IsLocalSlave(*Slave)) return false;
    // Use the same route replacement, generation, maximum size, priority and
    // per-peer queue admission rules as a client record received over UDP.
    FTsRepReader Record(Transfer.Data, Transfer.DataSize, false);
    Slave->Tick();
    ProcessClientMessageData(Record, *Slave);
    return true;
}

bool FTsRepRouterRunnable::QueueLocalClientPacket(const FTsRepEndpointKey& Endpoint, const void* Data, int32 BytesReceived)
{
    // Build the same trusted source envelope as TransferData. Main still checks
    // both boot IDs, the CRC, source endpoint and client session before dispatch.
    if (!Data || BytesReceived <= 0 || BytesReceived > int32(TsRepRouterProtocol::MaxPublicDatagram)) return false;
    FTsRepWriter_RouterData Header(Endpoint, InstanceId, InstanceId);
    if (Header.HasOverflowed() || Header.GetDataSize() != RouterEndpointEnvelopeBytes) return false;
    FScopeLock Lock(&LocalClientMutex);
    if (!bRunning || LocalClientPackets.Num() >= MaxLocalClientPackets) return false;
    TArray<uint8>& Packet = LocalClientPackets.EmplaceLast();
    Packet.Reserve(static_cast<int32>(RouterEndpointEnvelopeBytes) + BytesReceived);
    Packet.Append(Header.GetBuffer(), static_cast<int32>(Header.GetDataSize()));
    Packet.Append(static_cast<const uint8*>(Data), BytesReceived);
    // Start draining during large bursts, without signalling per datagram.
    if (LocalClientPackets.Num() == 256 && MainWorker) MainWorker->WakeForNetwork();
    bWakeMainAfterReceive = true;
    return true;
}

bool FTsRepRouterRunnable::PopLocalClientPacket(TArray<uint8>& OutPacket)
{
    FScopeLock Lock(&LocalClientMutex);
    if (!bRunning || LocalClientPackets.IsEmpty()) return false;
    OutPacket = MoveTemp(LocalClientPackets.First());
    LocalClientPackets.PopFirst();
    return true;
}

void FTsRepRouterRunnable::ProcessClientMessage(
    const uint16 OutDSPort,
    const FTsRepEndpointKey& Endpoint,
    const void* Data,
    const int32 BytesReceived)
{
    SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_ClientMsg)

    if (Endpoint.IsIPv6() && !TsRepSocket::IsIPv6Enabled())
    {
        TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::UnsupportedFamily, TEXT("lord_ipv6_deployment_gate"));
        return;
    }
    // Use hash map lookup instead of linear search for better performance
    if (FLordSideSlaveInfo* TargetSlave = SlaveInfos.Find(OutDSPort); TargetSlave && TargetSlave->IsSlaveAlive(FPlatformTime::Seconds()))
    {
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_ClientMsg_Transfer)
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_LordTick_ClientMsg_Transfer_TransferData)
        if (MainWorker && IsLocalSlave(*TargetSlave))
        {
            // A full inbox drops just as a saturated UDP receive buffer would.
            // Falling back here could let a newer datagram overtake the FIFO.
            if (!QueueLocalClientPacket(Endpoint, Data, BytesReceived))
            {
                INC_DWORD_STAT(STAT_TsRepRouter_ForwardSendFailures);
            }
        }
        else
        {
            TargetSlave->TransferData(RouterReceivingSocket, Endpoint, Data, BytesReceived);
        }
    }
    else
    {
        TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::EndpointLookupMiss, TEXT("public_packet_ds_route"));
    }
}

void FTsRepRouterRunnable::LordHeartbeatTick()
{
	const double NowSeconds = FPlatformTime::Seconds();
	const double PreviousSweepSeconds = LastLordHeartbeatSweepSeconds;
	const double SweepGapSeconds = PreviousSweepSeconds > 0.0 ? NowSeconds - PreviousSweepSeconds : 0.0;
	const bool bDeferDeadSlaveSweep = TsRepRouterLivenessPolicy::ShouldDeferDeadSlaveSweep(
		PreviousSweepSeconds, NowSeconds, GSlaveActiveTolerantTime);
	LastLordHeartbeatSweepSeconds = NowSeconds;

	if (bDeferDeadSlaveSweep)
	{
		// Give expired slaves one recovery interval without changing their last
		// received activity. Repeated stalls cannot renew this grace until the
		// slave sends another valid message.
		int32 NumSlavesGrantedGrace = 0;
		for (auto& SlaveInfoPair : SlaveInfos)
		{
			if (SlaveInfoPair.Value.Liveness.TryGrantStallGrace(NowSeconds, GSlaveActiveTolerantTime))
			{
				++NumSlavesGrantedGrace;
			}
		}

		UE_LOG(LogTsRep, Warning,
			TEXT("Lord heartbeat sweep resumed after %.3fs (tolerance %.3fs); granted one recovery interval to %d slaves. Previously used grace is not renewed."),
			SweepGapSeconds, GSlaveActiveTolerantTime, NumSlavesGrantedGrace);
	}

	TSet<uint16> DeadSlaveDSList;
	// Remove dead entries before sending death alerts to the surviving Slaves.
	for (auto SlaveIt = SlaveInfos.CreateIterator(); SlaveIt; ++SlaveIt)
	{
		if (!SlaveIt.Value().IsSlaveAlive(NowSeconds))
		{
			// Slave DS dead,
			// Destroy it from List,
			// Also send message to alert other living Slave DS to remove Data from it.
			DeadSlaveDSList.Add(SlaveIt.Value().DSPort);
			SlaveIt.Value().Destroy();
			SlaveIt.RemoveCurrent();
		}
	}

	SET_DWORD_STAT(STAT_TsRepRouter_LordActiveSlavesPerTick, SlaveInfos.Num());
	SET_DWORD_STAT(STAT_TsRepRouter_LordDeadSlavesPerTick, DeadSlaveDSList.Num());
	for (auto& [Port, SlaveInfo] : SlaveInfos)
	{
		// Only receipt of a fresh registration sends its ACK (and current client count).
		// Repeating the last sequence every router tick creates duplicate rejections and
		// cannot renew readiness. The next periodic registration retries a lost ACK.
		for (const uint16 DeadDSPort : DeadSlaveDSList)
		{
			SlaveInfo.SendSlaveDeadAlert(RouterReceivingSocket, DeadDSPort);
		}
	}
}

void FTsRepRouterRunnable::SlaveTick(const double WindowTimeSeconds)
{
    SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_SlaveTick)
	// All priority passes and early wakes consume the same global and peer
	// allowances. A stall earns one fresh window, with no accumulated credit.
	if (ClientSendTickId == 0 || WindowTimeSeconds < ClientByteWindowStart ||
		WindowTimeSeconds >= ClientByteWindowStart + kRouterTickIntervalSeconds)
	{
		ClientByteWindowStart = WindowTimeSeconds;
		ClientBytesRemaining = static_cast<SIZE_T>(FMath::Max(GSlaveMaxBytesPerTick, 0));
		++ClientSendTickId;
	}

    // Keep these calls outside SET_DWORD_STAT: stats macros compile out in Shipping and must not own
    // the FIFO-drain side effect. Each physical FIFO gets its own cap so low priority still advances
    // during a sustained high-priority producer burst.
    const int32 FifoDrainLimit = FMath::Max(GClientFifoDrainLimitPerPriority, 1);
    const uint32 HighPriorityBuffersCount = ProcessClientMessages(
        PendingMessageToClientList_HighPriority,
        MessageToClientCacheHighPriority,
        ActiveHighPriorityClients,
        FifoDrainLimit);
    const uint32 MiddlePriorityBuffersCount = ProcessClientMessages(
        PendingMessageToClientList_MiddlePriority,
        MessageToClientCacheLowPriority,
        ActiveLowPriorityClients,
        FifoDrainLimit);
    const uint32 LowPriorityBuffersCount = ProcessClientMessages(
        PendingMessageToClientList_LowPriority,
        MessageToClientCacheLowPriority,
        ActiveLowPriorityClients,
        FifoDrainLimit);
    SET_DWORD_STAT(STAT_HighPriorityBuffersCount, HighPriorityBuffersCount);
    SET_DWORD_STAT(STAT_MiddlePriorityBuffersCount, MiddlePriorityBuffersCount);
    SET_DWORD_STAT(STAT_LowPriorityBuffersCount, LowPriorityBuffersCount);
    SET_DWORD_STAT(STAT_TsRepRouter_ClientFifoMessagesDrainedPerTick,
        HighPriorityBuffersCount + MiddlePriorityBuffersCount + LowPriorityBuffersCount);
    if (HighPriorityBuffersCount == static_cast<uint32>(FifoDrainLimit))
    {
        INC_DWORD_STAT(STAT_TsRepRouter_ClientFifoDrainLimitHits);
    }
    if (MiddlePriorityBuffersCount == static_cast<uint32>(FifoDrainLimit))
    {
        INC_DWORD_STAT(STAT_TsRepRouter_ClientFifoDrainLimitHits);
    }
    if (LowPriorityBuffersCount == static_cast<uint32>(FifoDrainLimit))
    {
        INC_DWORD_STAT(STAT_TsRepRouter_ClientFifoDrainLimitHits);
    }

	// High and low priority share one global byte/work allowance. Reserve a small slice for low
	// priority only when it has backlog; unused high-priority capacity remains available to low.
	SIZE_T& GlobalBytesRemaining = ClientBytesRemaining;
	int32 WorkItemsRemaining = FMath::Max(GClientSendWorkLimit, 1);
	const int32 InitialWorkItems = WorkItemsRemaining;
	const bool bHasLowPriorityBacklog = !ActiveLowPriorityClients.IsEmpty();
	const bool bHasHighPriorityBacklog = !ActiveHighPriorityClients.IsEmpty();
	// If an operator reserves the entire tick for low priority, retain enough of the initial high
	// pass for one largest admissible datagram. This prevents either reservation from reducing the
	// high-priority opportunity to zero; low priority still receives all unused capacity next.
	const SIZE_T MinimumHighPriorityByteBudget =
		bHasHighPriorityBacklog && GSendBufferSizeHighPriority > 1
			? FMath::Min(
				GlobalBytesRemaining,
				static_cast<SIZE_T>(GSendBufferSizeHighPriority - 1))
			: 0;
	const int32 MinimumHighPriorityWorkBudget = bHasHighPriorityBacklog ? 1 : 0;
	const SIZE_T HighPriorityByteBudget = TsRepRouterQueuePolicy::CalculateHighPriorityByteBudget(
		GlobalBytesRemaining,
		static_cast<SIZE_T>(FMath::Max(GClientLowPriorityReservedBytes, 0)),
		bHasLowPriorityBacklog,
		MinimumHighPriorityByteBudget);
	const int32 HighPriorityWorkBudget = TsRepRouterQueuePolicy::CalculateHighPriorityWorkBudget(
		WorkItemsRemaining,
		GClientLowPriorityReservedWorkItems,
		bHasLowPriorityBacklog,
		MinimumHighPriorityWorkBudget);
	const int32 WorkItemsBeforeHighPriority = WorkItemsRemaining;
	bool bHitHighPriorityByteReservation = false;
	const SIZE_T InitialHighPriorityBytesSent = ProcessMessagesToClient(
		MessageToClientCacheHighPriority,
		ActiveHighPriorityClients,
		HighPriorityByteBudget,
		HighPriorityWorkBudget,
		GSendBufferSizeHighPriority,
		GlobalBytesRemaining,
		WorkItemsRemaining,
		bHitHighPriorityByteReservation);
	const int32 InitialHighPriorityWorkItems = WorkItemsBeforeHighPriority - WorkItemsRemaining;
	const bool bHitHighPriorityWorkReservation = bHasLowPriorityBacklog &&
		InitialHighPriorityWorkItems == HighPriorityWorkBudget &&
		!ActiveHighPriorityClients.IsEmpty();
	const int32 WorkItemsBeforeLowPriority = WorkItemsRemaining;
	bool bIgnoredPassByteLimit = false;
	const SIZE_T LowPriorityBytesSent = ProcessMessagesToClient(
		MessageToClientCacheLowPriority,
		ActiveLowPriorityClients,
		GlobalBytesRemaining,
		WorkItemsRemaining,
		GSendBufferSizeLowPriority,
		GlobalBytesRemaining,
		WorkItemsRemaining,
		bIgnoredPassByteLimit);
	const int32 LowPriorityWorkItems = WorkItemsBeforeLowPriority - WorkItemsRemaining;

	// Low priority has had its reserved opportunity. Reclaim any capacity it did not use so the
	// reservation guarantees progress without permanently reducing aggregate throughput.
	const int32 WorkItemsBeforeHighPriorityReclaim = WorkItemsRemaining;
	const SIZE_T ReclaimedHighPriorityBytesSent = ProcessMessagesToClient(
		MessageToClientCacheHighPriority,
		ActiveHighPriorityClients,
		GlobalBytesRemaining,
		WorkItemsRemaining,
		GSendBufferSizeHighPriority,
		GlobalBytesRemaining,
		WorkItemsRemaining,
		bIgnoredPassByteLimit);
	const int32 ReclaimedHighPriorityWorkItems =
		WorkItemsBeforeHighPriorityReclaim - WorkItemsRemaining;
	const SIZE_T HighPriorityBytesSent =
		InitialHighPriorityBytesSent + ReclaimedHighPriorityBytesSent;
	const int32 HighPriorityWorkItems =
		InitialHighPriorityWorkItems + ReclaimedHighPriorityWorkItems;
	SET_DWORD_STAT(STAT_TsRepRouter_ClientHighPriorityBytesPerTick, HighPriorityBytesSent);
	SET_DWORD_STAT(STAT_TsRepRouter_ClientLowPriorityBytesPerTick, LowPriorityBytesSent);
	SET_DWORD_STAT(STAT_TsRepRouter_ClientHighPriorityWorkItemsPerTick, HighPriorityWorkItems);
	SET_DWORD_STAT(STAT_TsRepRouter_ClientLowPriorityWorkItemsPerTick, LowPriorityWorkItems);
	SET_DWORD_STAT(STAT_TsRepRouter_ClientSendWorkItemsPerTick, InitialWorkItems - WorkItemsRemaining);
	if (bHitHighPriorityByteReservation)
	{
		INC_DWORD_STAT(STAT_TsRepRouter_ClientHighPriorityByteReservationExits);
	}
	if (bHitHighPriorityWorkReservation)
	{
		INC_DWORD_STAT(STAT_TsRepRouter_ClientHighPriorityWorkReservationExits);
	}
	if (WorkItemsRemaining == 0 &&
		(!ActiveHighPriorityClients.IsEmpty() || !ActiveLowPriorityClients.IsEmpty()))
	{
		INC_DWORD_STAT(STAT_TsRepRouter_ClientSendWorkLimitExits);
	}
	PruneInactiveClientState(FPlatformTime::Seconds());
	SET_DWORD_STAT(STAT_TsRepRouter_ClientQueueDepth, FMath::Max(PendingClientMessageCount.Load(), 0));
	SET_DWORD_STAT(STAT_TsRepRouter_ClientQueuePayloadBytes, static_cast<uint32>(FMath::Clamp<int64>(
		PendingClientMessageBytes.Load(), 0, MAX_uint32)));
	SET_DWORD_STAT(STAT_TsRepRouter_ClientAddressCacheEntries, ClientBandwidthTrackers.Num());

    // Update Lord status cache
    UpdateLordStatusCache();

    // Periodic Lord registration
    PeriodicLordRegistration();
}

uint32 FTsRepRouterRunnable::ProcessClientMessages(
    auto& LockFreeFIFOQueue,
    FClientMessageCache& MessageCache,
    TDeque<FTsRepRouterRoute>& ActiveClients,
    const int32 MaxMessagesToDrain)
{
    uint32 MessagesDrained = 0;

    while (MessagesDrained < static_cast<uint32>(MaxMessagesToDrain))
    {
        FMessageToClient* PendingData = LockFreeFIFOQueue.Pop();
        if (!PendingData)
        {
            break;
        }
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_SlaveTick1);

        FClientMessageQueue& ClientQueue = MessageCache.FindOrAdd(PendingData->PlayerUniqueId);
        if (ClientQueue.IsEmpty())
        {
            ActiveClients.PushLast(PendingData->PlayerUniqueId);
        }
        ClientQueue.EmplaceLast(MoveTemp(PendingData->Data), PendingData->AddedTimeSeconds, PendingData->bRecovery);

        ++MessagesDrained;
        delete PendingData;
    }

    return MessagesDrained;
}

SIZE_T FTsRepRouterRunnable::ProcessMessagesToClient(
    FClientMessageCache& MessageCache,
    TDeque<FTsRepRouterRoute>& ActiveClients,
    const SIZE_T MaxBytesThisPass,
	const int32 MaxWorkItemsThisPass,
    const int32 BufferSizeLimitation,
    SIZE_T& InOutGlobalBytesRemaining,
    int32& InOutWorkItemsRemaining,
	bool& OutHitPassByteLimit)
{
	OutHitPassByteLimit = false;
    // Use the correct socket based on role (Lord uses RouterReceivingSocket, Slave uses SlaveSendingSocket)
    FSocket* SendSocket = bLord ? RouterReceivingSocket : SlaveSendingSocket;
    if (!SendSocket)
    {
        UE_LOG(LogTsRepRouter, Verbose, TEXT("ProcessMessagesToClient: Send socket is null"));
        return 0;
    }

    SIZE_T BytesSentThisPass = 0;
    const double CurrentTime = FPlatformTime::Seconds();
	const int32 WorkLimitThisPass = FMath::Clamp(MaxWorkItemsThisPass, 0, InOutWorkItemsRemaining);
	int32 WorkItemsThisPass = 0;
	const int32 ClientsToVisit = ActiveClients.Num();
	bool bStopPass = false;

	// The active-client deque is the scheduling order. Visit each client at most once per pass and
	// append unfinished clients to the tail, so a budget exit cannot permanently favor TMap order.
	for (int32 ClientIndex = 0;
		ClientIndex < ClientsToVisit &&
		InOutWorkItemsRemaining > 0 &&
		WorkItemsThisPass < WorkLimitThisPass &&
		!ActiveClients.IsEmpty();
		++ClientIndex)
    {
        const FTsRepRouterRoute PlayerUniqueId = ActiveClients.First();
        ActiveClients.PopFirst();
        FClientMessageQueue* PendingMessages = MessageCache.Find(PlayerUniqueId);
        if (!PendingMessages || PendingMessages->IsEmpty())
        {
            MessageCache.Remove(PlayerUniqueId);
            continue;
        }

        const auto* Owner=SlaveInfos.Find(PlayerUniqueId.DSPort);
        const auto* Current=Owner ? Owner->Routes.Find(PlayerUniqueId.PlayerId) : nullptr;
        if (!bLord || !Owner || !Owner->IsSlaveAlive(CurrentTime) || Owner->Instance!=PlayerUniqueId.DSInstance ||
            !Current || !(*Current==PlayerUniqueId))
        {
            TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::EndpointLookupMiss, TEXT("queued_route_no_longer_active"));
            const SIZE_T Bytes=PendingMessages->First().Data.Num();
            PendingMessages->PopFirst(); ReleaseClientMessage(PlayerUniqueId,Bytes);
            --InOutWorkItemsRemaining; ++WorkItemsThisPass;
            if (PendingMessages->IsEmpty()) MessageCache.Remove(PlayerUniqueId);
            else ActiveClients.PushLast(PlayerUniqueId);
            continue;
        }
        FClientBandwidthTracker* BandwidthTracker = ClientBandwidthTrackers.Find(PlayerUniqueId);
        if (!BandwidthTracker || !BandwidthTracker->Address.IsValid())
        {
            FClientBandwidthTracker& ResolvedTracker = ClientBandwidthTrackers.FindOrAdd(PlayerUniqueId);
            ResolvedTracker.Address = TsRepSocket::Destination(PlayerUniqueId.Endpoint, SendSocket->GetProtocol());
            BandwidthTracker = &ResolvedTracker;
            INC_DWORD_STAT(STAT_TsRepRouter_ClientAddressCacheMisses);
        }

        BandwidthTracker->LastActivityTimeSeconds = CurrentTime;
        // Both priority passes use the same explicit generation, independent of tick duration.
        BandwidthTracker->ResetForTick(ClientSendTickId);
        const TSharedPtr<FInternetAddr>& ClientAddress = BandwidthTracker->Address;
        if (!ClientAddress.IsValid())
        {
            TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::EndpointLookupMiss, TEXT("socket_destination_unavailable"));
            const SIZE_T Bytes = PendingMessages->First().Data.Num();
            PendingMessages->PopFirst();
            ReleaseClientMessage(PlayerUniqueId,Bytes);
            --InOutWorkItemsRemaining;
            ++WorkItemsThisPass;
            if (PendingMessages->IsEmpty()) MessageCache.Remove(PlayerUniqueId);
            else ActiveClients.PushLast(PlayerUniqueId);
            continue;
        }

        int32 PeerWorkRemaining = FMath::Max(1, CVarClientWorkPerPeer.GetValueOnAnyThread());
		while (!PendingMessages->IsEmpty() && PeerWorkRemaining-- > 0 &&
			InOutWorkItemsRemaining > 0 &&
			WorkItemsThisPass < WorkLimitThisPass)
        {
            FMessageCachedSendToClient& PendingData = PendingMessages->First();
            const SIZE_T MessageSize = PendingData.Data.Num();
            --InOutWorkItemsRemaining;
			++WorkItemsThisPass;

            if (TsRepClientFlowControl::IsExpired(PendingData.AddedTimeSeconds, CurrentTime,
                FMath::Max(0.1f, CVarClientQueueMaxAge.GetValueOnAnyThread())))
            {
                PendingMessages->PopFirst();
                ReleaseClientMessage(PlayerUniqueId, MessageSize);
                INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueExpiredDrops);
                continue;
            }

            // Validate message size
            if (MessageSize == 0 || BufferSizeLimitation <= 0 ||
                MessageSize >= static_cast<SIZE_T>(BufferSizeLimitation))
            {
                UE_LOG(LogTsRepRouter, Verbose, TEXT("Message size %llu exceeds BufferSizeLimitation %d for client %s, skipping"),
                    MessageSize, BufferSizeLimitation, *ClientAddress->ToString(true));
                PendingMessages->PopFirst();
                ReleaseClientMessage(PlayerUniqueId, MessageSize);
                INC_DWORD_STAT(STAT_TsRepRouter_ClientOversizedDrops);
                continue;
            }

            // Check per-client bandwidth limit first
            if (GPerClientMaxBytesPerTick > 0 &&
                !BandwidthTracker->CanSend(MessageSize, FMath::Max(GPerClientMaxBytesPerTick, BufferSizeLimitation)))
            {
                // This client has exceeded their bandwidth limit this tick, move to next client
                INC_DWORD_STAT(STAT_TsRepRouter_ClientPerClientBudgetDeferrals);
                break;
            }

			const TsRepRouterQueuePolicy::EClientByteBudgetDecision ByteBudgetDecision =
				TsRepRouterQueuePolicy::EvaluateClientByteBudget(
					MessageSize,
					BytesSentThisPass,
					MaxBytesThisPass,
					InOutGlobalBytesRemaining);
			if (ByteBudgetDecision == TsRepRouterQueuePolicy::EClientByteBudgetDecision::GlobalLimit)
			{
				UE_LOG(LogTsRepRouter, Verbose, TEXT("Exceeded shared client bytes-per-tick limit, deferring remaining messages."));
				INC_DWORD_STAT(STAT_TsRepRouter_ClientGlobalBudgetExits);
				bStopPass = true;
				break;
			}
			if (ByteBudgetDecision == TsRepRouterQueuePolicy::EClientByteBudgetDecision::PassLimit)
			{
				OutHitPassByteLimit = true;
				bStopPass = true;
				break;
			}

            const SIZE_T NetworkHeaderBytes = PlayerUniqueId.Endpoint.IsIPv6() ? 48 : 28;
            if (!BandwidthTracker->SendBudget.TrySpend(MessageSize + NetworkHeaderBytes, PendingData.bRecovery,
                FPlatformTime::Seconds(), GetClientRateLimits(FMath::Max(GSendBufferSizeHighPriority, GSendBufferSizeLowPriority))))
            {
                INC_DWORD_STAT(STAT_TsRepRouter_ClientPerClientBudgetDeferrals);
                INC_DWORD_STAT(STAT_TsRepRouter_ClientRateDeferrals);
				if (PendingData.bRecovery) { INC_DWORD_STAT(STAT_TsRepRouter_ClientRecoveryRateDeferrals); }
                break;
            }
            int32 BytesSent = 0;
            bool bSent = false;
            {
                SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_ClientSocketSend);
                // FTsRepInstance::SendTo delegates directly to this virtual call whenever
                // bWithWatermark is false (the default used here). Avoid its thread-local Instance
                // lookup without changing the buffer, return value, or BytesSent contract.
                bSent = SendSocket->SendTo(
                    PendingData.Data.GetData(),
                    PendingData.Data.Num(),
                    BytesSent,
                    *ClientAddress);
            }
			const TsRepRouterQueuePolicy::EDatagramSendOutcome SendOutcome =
				TsRepRouterQueuePolicy::ClassifyDatagramSendOutcome(bSent, BytesSent, MessageSize);
            if (SendOutcome == TsRepRouterQueuePolicy::EDatagramSendOutcome::Complete)
            {
#if UE_BUILD_DEVELOPMENT
                // Count only this instance's successful public send. The router can
                // also relay other servers' traffic on a shared host.
                if (UNLIKELY(FRmtBenchmarkCounters::bEnabled) && PlayerUniqueId.DSInstance == InstanceId)
                {
                    FRmtBenchmarkCounters::RecordDatagram(BytesSent);
                }
#endif
                BytesSentThisPass += MessageSize;
                InOutGlobalBytesRemaining -= MessageSize;
                BandwidthTracker->RecordSent(BytesSent);
                INC_DWORD_STAT(STAT_TsRepRouter_ClientSendPackets);
                INC_DWORD_STAT_BY(STAT_TsRepRouter_ClientSendBytes, BytesSent);
                PendingMessages->PopFirst();
                ReleaseClientMessage(PlayerUniqueId, MessageSize);
            }
            else
            {
				PendingData.bRecovery = true; // Socket-level retries share the recovery sub-budget too.
				if (SendOutcome == TsRepRouterQueuePolicy::EDatagramSendOutcome::Partial)
                {
                    INC_DWORD_STAT(STAT_TsRepRouter_ClientPartialSends);
                }
                INC_DWORD_STAT(STAT_TsRepRouter_ClientSendFailures);
                INC_DWORD_STAT(STAT_TsRepRouter_ClientSendFailureDeferrals);
                UE_LOG(LogTsRepRouter, Verbose, TEXT("Failed to send client message to %s"), *ClientAddress->ToString(true));
                break;
            }
        }

        if (PendingMessages->IsEmpty())
        {
            MessageCache.Remove(PlayerUniqueId);
        }
        else
        {
            ActiveClients.PushLast(PlayerUniqueId);
        }

        if (bStopPass)
        {
            break;
        }
    }

    return BytesSentThisPass;
}

void FTsRepRouterRunnable::ReleaseClientMessage(const FTsRepRouterRoute& PlayerUniqueId, const SIZE_T PayloadBytes)
{
    FScopeLock AdmissionLock(&ProducerAdmissionMutex);
    --PendingClientMessageCount;
    PendingClientMessageBytes -= static_cast<int64>(PayloadBytes);
    if (FClientQueueUsage* Usage = ClientQueueUsage.Find(PlayerUniqueId))
    {
        --Usage->Items;
        Usage->Bytes -= PayloadBytes;
        if (Usage->Items == 0) ClientQueueUsage.Remove(PlayerUniqueId);
    }
}

void FTsRepRouterRunnable::PruneInactiveClientState(const double CurrentTimeSeconds)
{
    if (GClientAddressCacheLifetimeSeconds <= 0.0f ||
        CurrentTimeSeconds - LastClientStatePruneTimeSeconds < FMath::Min(10.0, static_cast<double>(GClientAddressCacheLifetimeSeconds)))
    {
        return;
    }

    LastClientStatePruneTimeSeconds = CurrentTimeSeconds;
    const auto RateLimits = GetClientRateLimits(FMath::Max(GSendBufferSizeHighPriority, GSendBufferSizeLowPriority));
    // Recreating a tracker starts with a full burst. Only forget idle peers after both
    // allowances would have refilled naturally, including unusually large configured bursts.
    const double MinimumIdleSeconds = FMath::Max(static_cast<double>(GClientAddressCacheLifetimeSeconds),
        FMath::Max(RateLimits.BurstBytes / RateLimits.BytesPerSecond,
            RateLimits.RetryBurstBytes / RateLimits.RetryBytesPerSecond));
    for (auto It = ClientBandwidthTrackers.CreateIterator(); It; ++It)
    {
        const FTsRepRouterRoute PlayerUniqueId = It.Key();
        const bool bHasQueuedMessages = MessageToClientCacheHighPriority.Contains(PlayerUniqueId) ||
            MessageToClientCacheLowPriority.Contains(PlayerUniqueId);
        if (!bHasQueuedMessages && CurrentTimeSeconds - It.Value().LastActivityTimeSeconds >= MinimumIdleSeconds)
        {
            It.RemoveCurrent();
        }
    }
}

void FTsRepRouterRunnable::ProcessSlaveUniversalDataBatch(
    FTsRepReader& Reader,
    const uint16 OutFromDSPort,
    FLordSideSlaveInfo* SourceSlaveInfo,
    const uint16 RecordCount)
{
    // ValidateSlaveMessagePayload already checked the full envelope before SlaveInfos mutation.
    Reader.Jump(sizeof(uint16));
    for (uint16 RecordIndex = 0; RecordIndex < RecordCount; ++RecordIndex)
    {
        uint16 RecordSize = 0;
        Reader << RecordSize;
        FTsRepReader RecordReader(Reader.GetCurrentData(), RecordSize, false);
        ProcessSlaveUniversalData(RecordReader, OutFromDSPort, SourceSlaveInfo);
        Reader.Jump(RecordSize);
    }
}

void FTsRepRouterRunnable::ProcessLordPortRegistration()
{
    static FTsRepWriter Writer;
	Writer.Reserve(128);

    while (const auto PendingData = PendingToSentLordPortList.Pop())
    {
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_SlaveTick2)

        Writer.Reset();
        FGuid TargetLord;
        uint64 Sequence = 0;
        {
            FScopeLock Lock(&RegistrationMutex);
            TargetLord = Registration.LordInstance;
            Sequence = Registration.BeginRequest();
        }
        TsRepRouterProtocol::WriteSlaveHeader(Writer,RouterMsg_SlaveHeartbeat,
            PendingData->DSPort,PendingData->SlavePort,InstanceId,TargetLord);
        Writer << Sequence;
        Writer << PendingData->NumClients;
        if (int32 BytesSent;
            SlaveSendingSocket && LordRouterAddress.IsValid() &&
            FTsRep::Instance().SendTo(SlaveSendingSocket, Writer.GetBuffer(), Writer.GetDataSize(), BytesSent, *LordRouterAddress))
        {
            if (SlaveCreatedTimeSeconds == 0)
            {
                SlaveCreatedTimeSeconds = FPlatformTime::Seconds();
            }
        }
        delete PendingData;
    }
}

void FTsRepRouterRunnable::ProcessUniversalDataTransfers()
{
	SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_UniversalDrain)
    LocalRelayPackets = 0;
    LocalRelaySeconds = 0.0;
    FGuid TargetLord;
    {
        FScopeLock Lock(&RegistrationMutex);
        if (!Registration.IsReady(FPlatformTime::Seconds())) return;
        TargetLord = Registration.LordInstance;
    }

	FTsRepWriter& Writer = UniversalTransferWriter;

	const double StartTimeSeconds = FPlatformTime::Seconds();
	int32 PacketsProcessed = 0;
	int32 MessagesProcessed = 0;
    int32 TransferWorkRemaining = FMath::Max(1, GClientSendWorkLimit);
    auto ExpireClientTransfer = [&](FServerSideUniversalData* Transfer)
    {
        if (Transfer->ClientPeerId.IsValid() &&
            (!FTsRep::Cache().IsEndpointRouteActive(Transfer->ClientPeerId.PlayerId,
                Transfer->ClientPeerId.EndpointGeneration,Transfer->ClientPeerId.PrimarySessionToken) ||
             TsRepClientFlowControl::IsExpired(Transfer->AddedTimeSeconds,
            FPlatformTime::Seconds(), FMath::Max(0.1f, CVarClientQueueMaxAge.GetValueOnAnyThread()))))
        {
            ReleaseUniversalTransfers(&Transfer, 1);
            INC_DWORD_STAT(STAT_TsRepRouter_ClientQueueExpiredDrops);
            return true;
        }
        return false;
    };
	int32 BytesSentThisTick = 0;
	uint32 BuiltBytesThisTick = 0;
	int32 SocketSendCalls = 0;
	uint32 SocketRequestedBytes = 0;
	int32 SendPreconditionFailures = 0;
	int32 WriterOverflowFailures = 0;
	int32 SocketUnavailableFailures = 0;
	int32 AddressUnavailableFailures = 0;
	bool bHitTimeBudget = false;
	bool bHitPacketBudget = false;
	const SIZE_T BatchMaxDatagramBytes = static_cast<SIZE_T>(FMath::Clamp(
		GUniversalTransferBatchMaxDatagramBytes,
		64,
		static_cast<int32>(TsRepWireCompat::UniversalBatchMaxDatagramBytes)));
	constexpr SIZE_T BatchHeaderBytes =
		TsRepWireCompat::UniversalBatchOuterPrefixBytes + sizeof(uint16);
	const bool bBatchEnabledForDrain = GUniversalTransferBatchEnabled;
	TArray<FServerSideUniversalData*, TInlineAllocator<TsRepWireCompat::UniversalBatchMaxRecords>> DatagramMessages;

	auto RecordBodyBytes = [](const FServerSideUniversalData& Transfer) -> SIZE_T
	{
		return TsRepWireCompat::UniversalRecordHeaderBytes + Transfer.DataSize;
	};
	auto AppendRecordBody = [](FTsRepWriter& Destination, const FServerSideUniversalData& Transfer)
	{
		Destination << Transfer.TransferType;
		Destination << Transfer.ToDSPort;
		Destination << Transfer.NetGUID;
		Destination.CopyFrom(Transfer.Data, Transfer.DataSize);
	};
	auto IsTimeBudgetExhausted = [&]()
	{
		return GUniversalTransferTimeBudgetSeconds > 0.0f &&
			FPlatformTime::Seconds() - StartTimeSeconds >= GUniversalTransferTimeBudgetSeconds;
	};

	while (TransferWorkRemaining-- > 0)
	{
		if (GUniversalTransferMaxPacketsPerTick > 0 &&
			PacketsProcessed >= GUniversalTransferMaxPacketsPerTick)
		{
			bHitPacketBudget = true;
			break;
		}
		if (PacketsProcessed > 0 && IsTimeBudgetExhausted())
		{
			bHitTimeBudget = true;
			break;
		}

		FServerSideUniversalData* FirstPendingData = TakeNextUniversalTransfer();
		if (!FirstPendingData)
		{
			break;
		}
		SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_SlaveTick3)
        if (ExpireClientTransfer(FirstPendingData)) continue;

        // A local record consumes both the universal transfer budget and a Lord
        // receive slot. Leave at least half of the Lord budget for public input.
        // Explicit batch mode retains the existing all-or-nothing UDP framing.
        if (!bBatchEnabledForDrain && TargetLord == InstanceId && bLord &&
            FirstPendingData->TransferType == RouterTransfer_ClientMessage && GLordMaxPacketsPerTick > 1)
        {
            if (LocalRelayPackets >= GLordMaxPacketsPerTick / 2 ||
                (GLordReceiveDataLoopLimitation > 0 && LocalRelaySeconds >= GLordReceiveDataLoopLimitation * 0.5))
            {
                DeferUniversalTransfer(FirstPendingData);
                break;
            }
            const double RelayStart = FPlatformTime::Seconds();
            if (RelayLocalClientTransfer(*FirstPendingData))
            {
                ++LocalRelayPackets;
                ++PacketsProcessed;
                ++MessagesProcessed;
                ReleaseUniversalTransfers(&FirstPendingData, 1);
                LocalRelaySeconds += FPlatformTime::Seconds() - RelayStart;
                continue;
            }
        }

		DatagramMessages.Reset();
		DatagramMessages.Add(FirstPendingData);
		bool bUseBatchFormat = false;

		{
			SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_UniversalBufferBuild);
			const SIZE_T FirstRecordBodyBytes = RecordBodyBytes(*FirstPendingData);
			const bool bFirstRecordFitsBatch = FirstRecordBodyBytes <= MAX_uint16 &&
				BatchHeaderBytes + sizeof(uint16) + FirstRecordBodyBytes <= BatchMaxDatagramBytes;
			SIZE_T PendingBatchBytes = BatchHeaderBytes + sizeof(uint16) + FirstRecordBodyBytes;

			if (bBatchEnabledForDrain && bFirstRecordFitsBatch)
			{
				while (TransferWorkRemaining-- > 0 && DatagramMessages.Num() < TsRepWireCompat::UniversalBatchMaxRecords)
				{
					if (IsTimeBudgetExhausted())
					{
						bHitTimeBudget = true;
						break;
					}

					FServerSideUniversalData* NextPendingData = TakeNextUniversalTransfer();
					if (!NextPendingData)
					{
						break;
					}

                    if (ExpireClientTransfer(NextPendingData)) continue;
					const SIZE_T NextRecordBodyBytes = RecordBodyBytes(*NextPendingData);
					const bool bNextRecordFits = NextRecordBodyBytes <= MAX_uint16 &&
						PendingBatchBytes + sizeof(uint16) + NextRecordBodyBytes <= BatchMaxDatagramBytes;
					if (!bNextRecordFits)
					{
						DeferUniversalTransfer(NextPendingData);
						if (DatagramMessages.Num() > 1)
						{
							INC_DWORD_STAT(STAT_TsRepRouter_UniversalBatchFullFlushes);
						}
						break;
					}

					DatagramMessages.Add(NextPendingData);
					PendingBatchBytes += sizeof(uint16) + NextRecordBodyBytes;
				}

				if (DatagramMessages.Num() > 1)
				{
					Writer.Reset();
                    TsRepRouterProtocol::WriteSlaveHeader(Writer,RouterMsg_SlaveUniversalDataBatch,
                        DSPort,TsRepPort,InstanceId,TargetLord);
					const uint16 RecordCount = static_cast<uint16>(DatagramMessages.Num());
					Writer << RecordCount;
					for (const FServerSideUniversalData* PendingData : DatagramMessages)
					{
						const uint16 RecordSize = static_cast<uint16>(RecordBodyBytes(*PendingData));
						Writer << RecordSize;
						AppendRecordBody(Writer, *PendingData);
					}
					bUseBatchFormat = true;
				}
			}

			if (!bUseBatchFormat)
			{
				if (!bFirstRecordFitsBatch)
				{
					INC_DWORD_STAT(STAT_TsRepRouter_UniversalBatchOversizedMessages);
				}
				Writer.Reset();
                TsRepRouterProtocol::WriteSlaveHeader(Writer,RouterMsg_SlaveUniversalData,
                    DSPort,TsRepPort,InstanceId,TargetLord);
				AppendRecordBody(Writer, *FirstPendingData);
			}
		}

		const uint32 BuiltDatagramBytes = static_cast<uint32>(Writer.GetDataSize());
		BuiltBytesThisTick += BuiltDatagramBytes;

		int32 BytesSent = 0;
		bool bSendCallSucceeded = false;
		const bool bWriterReady = !Writer.HasOverflowed();
		const bool bSocketReady = SlaveSendingSocket != nullptr;
		const bool bAddressReady = LordRouterAddress.IsValid();
		if (bWriterReady && bSocketReady && bAddressReady)
		{
			++SocketSendCalls;
			SocketRequestedBytes += BuiltDatagramBytes;
			SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_UniversalSocketSend);
			// The wrapper's default bWithWatermark=false path is exactly this call. Universal
			// router envelopes must never gain the gameplay watermark byte.
			bSendCallSucceeded = SlaveSendingSocket->SendTo(
				Writer.GetBuffer(),
				Writer.GetDataSize(),
				BytesSent,
				*LordRouterAddress);
		}
		else
		{
			++SendPreconditionFailures;
			if (!bWriterReady)
			{
				++WriterOverflowFailures;
			}
			if (!bSocketReady)
			{
				++SocketUnavailableFailures;
			}
			if (!bAddressReady)
			{
				++AddressUnavailableFailures;
			}
		}
		const TsRepRouterQueuePolicy::EDatagramSendOutcome SendOutcome =
			TsRepRouterQueuePolicy::ClassifyDatagramSendOutcome(
				bSendCallSucceeded,
				BytesSent,
				Writer.GetDataSize());

		++PacketsProcessed;
		MessagesProcessed += DatagramMessages.Num();
		if (SendOutcome == TsRepRouterQueuePolicy::EDatagramSendOutcome::Complete)
		{
			BytesSentThisTick += BytesSent;
			INC_DWORD_STAT(STAT_TsRepRouter_UniversalSendPackets);
			INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalSendBytes, BytesSent);
			INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalSendMessages, DatagramMessages.Num());
			if (bUseBatchFormat)
			{
				INC_DWORD_STAT(STAT_TsRepRouter_UniversalBatchedDatagrams);
				INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalBatchMessages, DatagramMessages.Num());
			}
			else
			{
				INC_DWORD_STAT(STAT_TsRepRouter_UniversalLegacyDatagrams);
			}
			ReleaseUniversalTransfers(DatagramMessages.GetData(), DatagramMessages.Num());
		}
		else
		{
			if (SendOutcome == TsRepRouterQueuePolicy::EDatagramSendOutcome::Partial)
			{
				INC_DWORD_STAT(STAT_TsRepRouter_UniversalPartialSends);
			}
			INC_DWORD_STAT(STAT_TsRepRouter_UniversalSendFailures);
			INC_DWORD_STAT(STAT_TsRepRouter_UniversalSendFailureDeferrals);
			INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalSendRetryMessages, DatagramMessages.Num());
			TsRepRouterQueuePolicy::PrependRetryBatch(DeferredUniversalTransfers, DatagramMessages);
			break;
		}
	}

	int32 QueueDepth = 0;
	int64 QueuePayloadBytes = 0;
	GetUniversalTransferQueueState(QueueDepth, QueuePayloadBytes);
	SET_DWORD_STAT(STAT_TsRepRouter_UniversalQueueDepth, static_cast<uint32>(FMath::Max(QueueDepth, 0)));
	SET_DWORD_STAT(
		STAT_TsRepRouter_UniversalQueuePayloadBytes,
		static_cast<uint32>(FMath::Min<int64>(FMath::Max<int64>(QueuePayloadBytes, 0), MAX_uint32)));
	SET_DWORD_STAT(STAT_TsRepRouter_UniversalDeferredRetryDepth, DeferredUniversalTransfers.Num());
	SET_DWORD_STAT(STAT_TsRepRouter_UniversalPacketsPerTick, PacketsProcessed);
	SET_DWORD_STAT(STAT_TsRepRouter_UniversalMessagesPerTick, MessagesProcessed);
	SET_DWORD_STAT(STAT_TsRepRouter_UniversalBytesPerTick, BytesSentThisTick);
	INC_DWORD_STAT(STAT_TsRepRouter_UniversalDrainCalls);
	if (PacketsProcessed > 0)
	{
		INC_DWORD_STAT(STAT_TsRepRouter_UniversalActiveDrainCalls);
	}
	INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalBuiltDatagrams, PacketsProcessed);
	INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalBuiltMessages, MessagesProcessed);
	INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalBuiltBytes, BuiltBytesThisTick);
	INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalSocketSendCalls, SocketSendCalls);
	INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalSocketRequestedBytes, SocketRequestedBytes);
	INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalSendPreconditionFailures, SendPreconditionFailures);
	INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalWriterOverflowFailures, WriterOverflowFailures);
	INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalSocketUnavailableFailures, SocketUnavailableFailures);
	INC_DWORD_STAT_BY(STAT_TsRepRouter_UniversalAddressUnavailableFailures, AddressUnavailableFailures);
	if (QueueDepth > 0 && bHitTimeBudget)
	{
		INC_DWORD_STAT(STAT_TsRepRouter_UniversalTimeBudgetExits);
	}
	if (QueueDepth > 0 && bHitPacketBudget)
	{
		INC_DWORD_STAT(STAT_TsRepRouter_UniversalPacketBudgetExits);
	}
}

void FTsRepRouterRunnable::UpdateLordStatusCache()
{
    while (const auto PendingData = PendingToSentSlaveLordStatusList.Pop())
    {
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_SlaveTick4)
        LordActiveTimeSeconds = PendingData->ActiveTimeSeconds;
        delete PendingData;
    }
}

void FTsRepRouterRunnable::PeriodicLordRegistration()
{
    // Linux may select CLOCK_REALTIME. At epoch-sized values a float advances
    // only every 128 seconds, letting the two-second route lease expire.
    const double CurrentTime = FPlatformTime::Seconds();

    if (DSPort > 0 && TsRepPort > 0 &&
        (CurrentTime - LastRegistrationSentSeconds) > GSlaveSendPortToLordSecondsDelta)
    {
        SCOPE_CYCLE_COUNTER(STAT_TsRepRouter_SlaveTick5)

        PushPortToLord(DSPort, TsRepPort, FTsRep::Thread()[ERepFun_Variables]->NumClients.Load());
        LastRegistrationSentSeconds = CurrentTime;
        if (!IsReady() && CurrentTime - LastIncompatibilityLogSeconds >= 5.0)
        {
            TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::RouterReadinessFailure, TEXT("registration_watchdog"));
            LastIncompatibilityLogSeconds = CurrentTime;
            uint64 BindAttempts = 0;
            const FString Detail = GetReadinessFailureDetail(&BindAttempts);
            UE_LOG(LogTsRepRouter, Warning, TEXT("[RouterProtocol] DS=%u is not ready: awaiting compatible Lord registration ACK (revision=%u envelope=%u families=%u maxDatagram=%u). Client and universal forwarding is withheld. bind_attempts=%llu detail=%s"),
                DSPort,TsRepRouterProtocol::Revision,TsRepRouterProtocol::EnvelopeVersion,
                TsRepRouterProtocol::DualStackPolicy,TsRepRouterProtocol::MaxInternalDatagram, BindAttempts, *Detail);
        }
    }
}

void FTsRepRouterRunnable::DoStop()
{
	{
		FScopeLock AdmissionLock(&ProducerAdmissionMutex);
		bAcceptingMessages = false;
	}

	// Clear all pending queues
	// Pop All of PendingMessageToClientList & destroy them.
	while (const auto* PendingData = PendingMessageToClientList_HighPriority.Pop())
	{
		ReleaseClientMessage(PendingData->PlayerUniqueId, PendingData->Data.Num());
		delete PendingData;
	}
    while (const auto* PendingData = PendingMessageToClientList_MiddlePriority.Pop())
    {
        ReleaseClientMessage(PendingData->PlayerUniqueId, PendingData->Data.Num());
        delete PendingData;
    }
    while (const auto* PendingData = PendingMessageToClientList_LowPriority.Pop())
    {
        ReleaseClientMessage(PendingData->PlayerUniqueId, PendingData->Data.Num());
        delete PendingData;
    }
	// Pop All of PendingToSentLordPortList & destroy them.
	while (const auto* PendingData = PendingToSentLordPortList.Pop())
	{
		delete PendingData;
	}
	// The accounting cap includes both the lock-free FIFO and retry storage. Release both through
	// the same path used after a successful send so payload bytes cannot leak across shutdown.
	TArray<FServerSideUniversalData*> UniversalTransfersToRelease;
	while (FServerSideUniversalData* PendingData = PendingToSentLordUniversalDataList.Pop())
	{
		UniversalTransfersToRelease.Add(PendingData);
	}
	UniversalTransfersToRelease.Append(DeferredUniversalTransfers);
	DeferredUniversalTransfers.Reset();
	ReleaseUniversalTransfers(UniversalTransfersToRelease.GetData(), UniversalTransfersToRelease.Num());
	// Pop All of PendingToSentSlaveLordStatusList & destroy them.
	while (const auto* PendingData = PendingToSentSlaveLordStatusList.Pop())
	{
		delete PendingData;
	}

	bSlaveSocketInitialized.Store(false);
	{
		FScopeLock Lock(&LocalClientMutex);
		LocalClientPackets.Empty();
	}
	// Cleanup sockets using subsystem
	const auto SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);

	if (RouterReceivingSocket)
	{
		RouterReceivingSocket->Close();
		SocketSubsystem->DestroySocket(RouterReceivingSocket);
		RouterReceivingSocket = nullptr;
	}
	RouterSenderAddress.Reset();
	LordRouterAddress.Reset();
	RouterReceiveBuffer.Empty();

	if (SlaveSendingSocket)
	{
		SlaveSendingSocket->Close();
		SocketSubsystem->DestroySocket(SlaveSendingSocket);
		SlaveSendingSocket = nullptr;
	}
	PendingClientMessageCount = 0;
	PendingClientMessageBytes = 0;
    ClientQueueUsage.Empty();
	{
		FScopeLock QueueStateLock(&UniversalTransferQueueStateMutex);
		PendingUniversalTransferCount = 0;
		PendingUniversalTransferPayloadBytes = 0;
        UniversalClientQueueUsage.Empty();
	}
	SET_DWORD_STAT(STAT_TsRepRouter_UniversalQueueDepth, 0);
	SET_DWORD_STAT(STAT_TsRepRouter_UniversalQueuePayloadBytes, 0);
	SET_DWORD_STAT(STAT_TsRepRouter_UniversalDeferredRetryDepth, 0);
	MessageToClientCacheHighPriority.Empty();
	MessageToClientCacheLowPriority.Empty();
	ActiveHighPriorityClients.Empty();
	ActiveLowPriorityClients.Empty();
	ClientBandwidthTrackers.Empty();
	ClientSendTickId = 0;
	ClientByteWindowStart = 0.0;
	ClientBytesRemaining = 0;

	// Cleanup slave information
	for (auto& [Port, SlaveInfo] : SlaveInfos)
	{
		SlaveInfo.Destroy();
	}
	SlaveInfos.Empty();
    DSBootRegistry = {};
}

FMessageCachedSendToClient::FMessageCachedSendToClient(TArray<uint8>&& InBufferData, const double InAddedTime, const bool bInRecovery)
	: Data(MoveTemp(InBufferData)), AddedTimeSeconds(InAddedTime), bRecovery(bInRecovery)
{
}
