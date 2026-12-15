#include "TsRepSocket.h"
#include "TsRepIPv6Diagnostics.h"
#include "Sockets.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "HAL/FileManager.h"
#include "SocketSubsystem.h"
#include "Common/UdpSocketBuilder.h"
#include "Interfaces/IPv4/IPv4Endpoint.h"
#include "TsRepRouter.h"
#include "TsRepThread.h"
#include "TsRep.h"
#include "TsRepNetGUID.h"
#include "TsRepProtocal.h"
#include "TsRepClientHandshakePolicy.h"
#include "TsRepClientReceiveDrainPolicy.h"
#include "TsRepPacketCompression.h"
#include "TsRepWireCompat.h"
#include "TsRepClientWire.h"
#include "TsRepClientStartupPolicy.h"
#include "HAL/ThreadManager.h"
#include "Engine/PackageMapClient.h"
#include "GameNetDriver.h"
#include "GameNetConnection.h"
#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "TsRepClientReconnectFailure.h"
#include <atomic>

DECLARE_MEMORY_STAT(TEXT( "TsRepThread Memory3" ), STAT_TsRepThread_Memory3, STATGROUP_TsRepThread);
DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory5" ), STAT_TsRepThread_Memory5, STATGROUP_TsRepThread );
DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory6" ), STAT_TsRepThread_Memory6, STATGROUP_TsRepThread );
DECLARE_MEMORY_STAT( TEXT( "TsRepThread Memory7" ), STAT_TsRepThread_Memory7, STATGROUP_TsRepThread );
DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("Client Receive Drain Cap Hits"), STAT_TsRepThread_ClientReceiveDrainCapHits, STATGROUP_TsRepThread);

float GTryToReconnectTimeDelta = 1.0f;
FAutoConsoleVariableRef CVarTryToReconnectTimeDelta(
	TEXT("tsrep.TryToReconnectTimeDelta"),
	GTryToReconnectTimeDelta,
	TEXT("When there's something set here, when last received msg time exceed this value, will request to Handshake again.")
	);

float GClientSocketReconnectionTimeoutSeconds = 10.0f;
FAutoConsoleVariableRef CVarClientSocketReconnectionTimeoutSeconds(
	TEXT("tsrep.ClientSocketReconnectionTimeoutSeconds"),
	GClientSocketReconnectionTimeoutSeconds,
	TEXT("When trying to Connect to the server, will create ClientSocket, if longtime no Receiving Message fromt the Server through this Socket, Should recreate it.")
	);

int32 GClientReconnectTryMax = 10;
static TAutoConsoleVariable<int32> CVarClientInitialHandshakeTryMax(
	TEXT("tsrep.ClientInitialHandshakeTryMax"), 5,
	TEXT("主连接首次 TsRep 握手失败的最大重试次数；已成功握手的重连使用原阈值。"), ECVF_Default);
FAutoConsoleVariableRef CVarClientReconnectTryMax(
	TEXT("tsrep.ClientReconnectTryMax"),
	GClientReconnectTryMax,
	TEXT("If overdue this value, Will Stop retry connect to the Server, and return to home page.")
	);

static TAutoConsoleVariable<int32> CVarClientReceivePacketsPerTick(
	TEXT("tsrep.ClientReceivePacketsPerTick"),
	TsRepClientReceiveDrainPolicy::DefaultPacketBudget,
	TEXT("Maximum UDP datagrams drained by the client rep thread per tick. Values <= 0 use the safe default of 64; values above 4096 are clamped. The bounded drain prevents short server bursts from overflowing the client socket while preserving rep-thread fairness.")
	);

float GClientDataRetryMax_Replay = 50.0f;
FAutoConsoleVariableRef CVarClientDataRetryMax_Replay(
	TEXT("tsrep.ClientDataRetryMax_Replay"),
	GClientDataRetryMax_Replay,
	TEXT("Will give up this data when delta time seconds exceed this value (Replay) .")
	);

// Cooldown between client missing-packet reports for the SAME unresolved gap. When a gap persists
// below the large-gap threshold (GLargePacketGapThreshold), the client will not re-report it until
// this many seconds have elapsed. This is also the cadence that re-seeds the server's fairness-cap
// remainder: when the server's per-drain resend cap (tsrep.RawResendPerDrainCap) engages, the
// uncapped remainder is NOT re-deferred by the server -- it is left for the client's next missing
// report to re-seed a fresh deferred entry. So this interval directly bounds how long a capped gap
// sits un-resent, and how large each report's missing-ID list grows (the server resets the
// connection once a single report exceeds tsrep.RawDataMissingCountLimitation). Was 5.0s; lowered
// to 2.0s after live data showed 46-player / ~18%-loss sessions brushing the 2000-ID reset limit
// (reports of 2002-2020 IDs) because 5s let the gap grow too large between reports. 2.0s keeps
// each report's gap well under the reset limit at the observed ~400-ID/s growth rate. Raise again
// if uplink missing-report bandwidth becomes a concern; lower toward 1.0s under heavier loss.
float GSendMissingPacketIdDeltaSeconds = 2.0f;
FAutoConsoleVariableRef CVarSendMissingPacketIdDeltaSeconds(
	TEXT("tsrep.SendMissingPacketIdDeltaSeconds"),
	GSendMissingPacketIdDeltaSeconds,
	TEXT("Cooldown (seconds) between client missing-packet reports for the same unresolved gap.")
	TEXT(" Also the cadence that re-seeds the server's fairness-cap remainder (the server does NOT")
	TEXT(" re-defer the capped remainder -- it waits for the client's next report). Bounds both the")
	TEXT(" gap-tail latency and how large each report's missing-ID list grows before the server's")
	TEXT(" RawDataMissingCountLimitation reset. Default: 2.0 (was 5.0).")
	);

bool GIsTsRepThreadClientDebugEnabled = false;
FAutoConsoleVariableRef CVarIsTsRepThreadClientDebugEnabled(
	TEXT("tsrep.IsTsRepThreadClientDebugEnabled"),
	GIsTsRepThreadClientDebugEnabled,
	TEXT("If enabled, will log LogTsRepThread on the Client specified.")
	);

bool GIgnoreMissingBunchIdCheck = true;
FAutoConsoleVariableRef CVarIgnoreMissingBunchIdCheck(
	TEXT("tsrep.IgnoreMissingBunchIdCheck"),
	GIgnoreMissingBunchIdCheck,
	TEXT("Deprecated compatibility setting. Reassembled packets now always track both inner raw IDs")
	TEXT(" and the outer divided ID; changing this value no longer disables divided ACK/recovery.")
	);

bool GIsNetDriverGUIDCacheFixEnabled = true;
FAutoConsoleVariableRef CVarIsNetDriverGUIDCacheFixEnabled(
	TEXT("tsrep.IsNetDriverGUIDCacheFixEnabled"),
	GIsNetDriverGUIDCacheFixEnabled,
	TEXT("If enabled, will try to fix NetDriver's GUID Cache issue when receiving NetGUID from TsRep Replication.")
);

// Master switch for client-side (receiver) per-bunch bandwidth profiling. Default OFF: when off the
// capture block in ClientReceivePacketData is skipped entirely, so the receive hot path is unchanged.
// Turn on together with tsrep.WsDebug.Enable to feed the "Client RX" tab of the RepStats dashboard.
bool GClientBandwidthProfileEnabled = false;
FAutoConsoleVariableRef CVarClientBandwidthProfileEnabled(
	TEXT("tsrep.ClientBandwidthProfile.Enable"),
	GClientBandwidthProfileEnabled,
	TEXT("Client-only: capture per-received-bunch bandwidth records for the RepStats dashboard's Client RX tab. Default 0 (off).")
);

// Invalid message type marker for debug purposes
static constexpr uint8 kInvalidMessageType = 255;

// Reliable RPC ack timeout (seconds). Defined in TsRepRPCArchive.cpp, exposed via
// tsrep.RPCAckedTimeoutSeconds. Used here to drive the ping-scaled resend window.
extern float GRPCAckedTimeoutSeconds;
extern float GClientProofRetryStallPauseSeconds;
static bool HasRecentClientPrimaryReceive(double NowSeconds);

// Default initial capacity for packet data writer buffer
#if UE_EDITOR
static constexpr int32 kDefaultPacketWriterCapacity = 1024 * 1000;
#else
static constexpr int32 kDefaultPacketWriterCapacity = 1024 * 4;
#endif

static void CloseTsRepClientSocket(FSocket* Socket)
{
	Socket->Close();
	if (ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM))
	{
		Subsystem->DestroySocket(Socket);
	}
}

FSocket* FTsRepRunnable::PinClientSocketForWait()
{
	FScopeLock Lock(&ClientEndpointHandshakeMutex);
	check(!PinnedClientSocket);
	PinnedClientSocket = ClientSocket;
	return PinnedClientSocket;
}

void FTsRepRunnable::ReleaseClientSocketAfterWait(FSocket* Socket)
{
	FScopeLock Lock(&ClientEndpointHandshakeMutex);
	check(Socket && Socket == PinnedClientSocket);
	PinnedClientSocket = nullptr;
	if (ClientSocket != Socket)
	{
		// The old endpoint was revoked while waiting. Closing it here keeps
		// destruction off the game thread and cannot affect its successor.
		Lock.Unlock();
		CloseTsRepClientSocket(Socket);
	}
}

bool FTsRepRunnable::WaitForClientRead(uint32 WaitMs)
{
	// A readable socket that made no receive progress (e.g. a zero-length
	// datagram) must fall back to the normal timed wait instead of spinning.
	if (bPlayingReplay || bClientReadWakePending)
	{
		bClientReadWakePending = false;
		return false;
	}
	FSocket* Socket = PinClientSocketForWait();
	if (!Socket) return false;

	// RPC sends, session replacement and cancellation retain the handshake
	// lock only for their own work. Stop joins the worker before teardown.
	const double Start = FPlatformTime::Seconds();
	const uint32 TimeoutMs = FMath::Min(WaitMs, 10u);
	bClientReadWakePending = Socket->Wait(ESocketWaitConditions::WaitForRead, FTimespan::FromMilliseconds(TimeoutMs));
	ReleaseClientSocketAfterWait(Socket);
	// Some socket implementations fail immediately on error or unsupported
	// waits. Sleep through any unspent timeout instead of polling again.
	if (!bClientReadWakePending)
	{
		const int32 RemainingMs = static_cast<int32>(TimeoutMs) -
			FMath::RoundToInt32((FPlatformTime::Seconds() - Start) * 1000.0);
		if (RemainingMs > 0) WorkerWake->Wait(static_cast<uint32>(RemainingMs));
	}
	return true;
}

void FTsRepRunnable::DestroyClientSocket()
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	PendingWireSessionActivationId = 0;
	PendingWireSessionActivationSocketGeneration = 0;
	PendingWireSessionActivationGeneration = 0;
	bClientReliableRPCStallPauseActive = false;
	if (ActiveWireSessionId.Exchange(0) != 0)
	{
		ClientSessionGeneration.IncrementExchange();
	}
	ClientDestroyReceivedBuffer();
	// Receipts and partial packets belong to this socket generation. A terminal
	// failure can retire it even if the worker registry is not fully initialized.
	if (ClientSocket || ClientSocketPrimarySessionToken != 0)
	{
		FTsRep::Instance().TsRepDividedPacketManager.Clear();
		FTsRep::Cache().ReliableRPCs.Reset();
	}
	ClientEndpointHandshakeState.OnSocketDestroyed();
	ClientSocketPrimarySessionToken = 0;
	if (ClientSocket)
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("Client Socket Destroyed."));

		FSocket* Retired = ClientSocket;
		ClientSocket = nullptr;
		RemoteServerAddress.Reset();
		if (Retired != PinnedClientSocket)
		{
			CloseTsRepClientSocket(Retired);
		}
	}
}

bool FTsRepRunnable::ReCreateClientSocket(const FTsRepEndpointKey& Endpoint,
	const uint64 ExpectedPrimarySessionToken)
{
	// Credential replacement is a game-thread operation. Keep the endpoint ownership check,
	// socket creation, and any failure callback in the same primary epoch so an old worker
	// destination can never close a successor whose typed init has not been consumed yet.
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (!TsRepClientStartupPolicy::CanUsePrimaryEndpoint(ExpectedPrimarySessionToken,
		ClientPrimarySessionToken, bIncompatibleKickCommitted)) return false;
	ISocketSubsystem* SocketSubsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!SocketSubsystem || !Endpoint.IsValid(true))
	{
		UE_LOG(LogTsRepThread, Error,
			TEXT("ReCreateClientSocket rejected router endpoint [%s]."), *Endpoint.ToString());
		FailClientSecondaryStartup(TEXT("TsRep.InvalidPrimaryEndpoint"));
		return false;
	}

	// The Rep thread owns this mutable address. It is derived from the immutable snapshot, so
	// nothing here shares the primary connection's FInternetAddr across threads.
	auto ApplyDestination = [this, SocketSubsystem, &Endpoint]()
	{
		RemoteServerAddress = Endpoint.ToInternetAddr(SocketSubsystem);
		if (RemoteServerAddress.IsValid())
		{
			// 主连接 bootstrap 的端口跟随会话，不修改进程级端口缓存。
			RemoteServerAddress->SetPort(ClientRouterPort ? ClientRouterPort : TS_REP_ROUTER_PORT);
		}
	};

	// Check if existing socket is still valid and recent
	if (ClientSocket && ClientSocketPrimarySessionToken == ClientPrimarySessionToken &&
		FPlatformTime::Seconds() - ClientCreateSocketTime < GClientSocketReconnectionTimeoutSeconds)
	{
		// Validate socket state before reusing
		if (ClientSocket->GetProtocol() == Endpoint.GetProtocolType() && ClientSocket->GetConnectionState() != SCS_ConnectionError)
		{
			ApplyDestination();
			return RemoteServerAddress.IsValid();
		}
		// Socket is in error state, needs recreation
		UE_LOG(LogTsRepThread, Warning, TEXT("ClientSocket in error state despite being recent, recreating."));
	}

	// 1 First Destroy the Old One.
	DestroyClientSocket();
	// 2 Then Create a new ClientSocket.
	RemoteServerAddress.Reset();
	ApplyDestination();
	if (!RemoteServerAddress.IsValid())
	{
		UE_LOG(LogTsRepThread, Error,
			TEXT("Failed to derive RemoteServerAddress for router endpoint [%s] in ReCreateClientSocket"),
			*Endpoint.ToString());
		FailClientSecondaryStartup(TEXT("TsRep.UnsupportedEndpointFamily"));
		return false;
	}

	// The socket family comes from the endpoint key itself. Deriving it from the address object
	// would always yield IPv4, because CreateInternetAddr() with no argument returns an
	// IPv4-typed address; that silently kept the client IPv4-only (plan section 6).
	const FName Protocol = Endpoint.GetProtocolType();
	FString SocketError;
#if WITH_DEV_AUTOMATION_TESTS
	// An acceptance host can fault exactly one client secondary bind after its real
	// primary bootstrap. Reuse the per-call socket seam so Lord/DS sockets and later
	// clients in this process keep their ordinary bind behavior.
	static std::atomic<bool> bAcceptanceBindFaultConsumed{false};
	static std::atomic<bool> bAcceptanceV6OnlyFaultConsumed{false};
	bool bInjectAcceptanceBindFault = false;
	bool bInjectAcceptanceV6OnlyFault = false;
	if (Endpoint.IsIPv6() && ClientPlayerId.Load() != 0 &&
		FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")) &&
		FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceFailSecondaryBindOnce")))
	{
		bool bExpected = false;
		bInjectAcceptanceBindFault = bAcceptanceBindFaultConsumed.compare_exchange_strong(bExpected, true);
	}
	if (Endpoint.IsIPv6() && ClientPlayerId.Load() != 0 &&
		FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")) &&
		FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceFailSecondaryV6OnlyOnce")))
	{
		bool bExpected = false;
		bInjectAcceptanceV6OnlyFault = bAcceptanceV6OnlyFaultConsumed.compare_exchange_strong(bExpected, true);
	}
	if (bInjectAcceptanceV6OnlyFault)
	{
		TsRepSocket::FCreateBoundTestHooks Hooks;
		Hooks.bFailIPv6OptionWithNativeError = true;
		ClientSocket = TsRepSocket::CreateBoundForTests(Protocol, 0, false,
			TS_REP_MAX_BUFFER_SIZE * 1024, TS_REP_MAX_BUFFER_SIZE_CS * 1024, Hooks, &SocketError);
		UE_LOG(LogTsRepThread, Display,
			TEXT("TsRep.Acceptance.SecondaryV6OnlyFault family=IPv6 option_attempts=%d native_option_failures=%d bind_attempts=%d destroyed_sockets=%d primary_token=%llu error=%s"),
			Hooks.OptionAttempts, Hooks.NativeOptionFailures, Hooks.BindAttempts,
			Hooks.DestroyedSockets, ClientPrimarySessionToken, *SocketError);
	}
	else if (bInjectAcceptanceBindFault)
	{
		TsRepSocket::FCreateBoundTestHooks Hooks;
		Hooks.bFailBind = true;
		ClientSocket = TsRepSocket::CreateBoundForTests(Protocol, 0, false,
			TS_REP_MAX_BUFFER_SIZE * 1024, TS_REP_MAX_BUFFER_SIZE_CS * 1024, Hooks, &SocketError);
		UE_LOG(LogTsRepThread, Display,
			TEXT("TsRep.Acceptance.SecondaryBindFault family=IPv6 bind_attempts=%d destroyed_sockets=%d primary_token=%llu"),
			Hooks.BindAttempts, Hooks.DestroyedSockets, ClientPrimarySessionToken);
	}
	else if (ClientSocketFactoryForTests)
	{
		ClientSocket = ClientSocketFactoryForTests(Protocol, SocketError);
	}
	else
#endif
	{
		ClientSocket = TsRepSocket::CreateBound(Protocol, 0, false,
			TS_REP_MAX_BUFFER_SIZE * 1024, TS_REP_MAX_BUFFER_SIZE_CS * 1024, &SocketError);
	}

	if (!ClientSocket)
	{
		UE_LOG(LogTsRepThread, Error, TEXT("TsRep.SecondarySocketStartupFailed IPv%u: %s"),
			Endpoint.IsIPv6() ? 6u : 4u, *SocketError);
		RemoteServerAddress.Reset();
		FailClientSecondaryStartup(TEXT("TsRep.SecondarySocketStartupFailed"));
		return false;
	}

	ClientCreateSocketTime = FPlatformTime::Seconds();
	ClientEndpointHandshakeState.OnSocketCreated();
	ClientSocketPrimarySessionToken = ClientPrimarySessionToken;
	auto BoundAddress = SocketSubsystem->CreateInternetAddr(Protocol);
	ClientSocket->GetAddress(*BoundAddress);
	const bool bReadBoundAddress = BoundAddress->GetPort() > 0;
	UE_LOG(LogTsRepThread, Log, TEXT("TsRep.SecondarySocketReady socket_family=IPv%u local=[%s] router=[%s]"),
		ClientSocket->GetProtocol() == FNetworkProtocolTypes::IPv6 ? 6u : 4u,
		bReadBoundAddress ? *BoundAddress->ToString(true) : TEXT("readback_failed"), *Endpoint.ToString());
	return true;
}

void FTsRepRunnable::FailClientSecondaryStartup(const FString& Reason)
{
	TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::StartupRollback, TEXT("client_secondary_startup"));
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	const TWeakObjectPtr<UGameNetConnection> ExpectedConnection = ClientPrimaryConnection;
	const uint64 ExpectedToken = ClientPrimarySessionToken;
	DestroyClientSocket();
	TsRepClientStartupPolicy::ClearFailedHandshake(ClientEndpointHandshakeState);
	ClientPlayerId.Store(0);
	ClientSessionGeneration.IncrementExchange();
	bIncompatibleKickCommitted = true;
	ServerEndpoint = FTsRepEndpointKey{};
	ServerEndpointPrimarySessionToken = 0;
	ServerPort.Store(0);
	UE_LOG(LogTsRepThread, Error, TEXT("%s: secondary startup rolled back; protocol=%u required_features=0x%llX primary_token=%llu"),
		*Reason, TsRepWireCompat::TsRepProtocolVersion, TsRepWireCompat::TsRepRequiredFeatureBitsV3, ExpectedToken);
#if WITH_DEV_AUTOMATION_TESTS
	if (ClientStartupFailureCloseForTests)
	{
		ClientStartupFailureCloseForTests(ExpectedToken, Reason);
		return;
	}
#endif
	AsyncTask(ENamedThreads::GameThread, [ExpectedConnection, ExpectedToken, Reason]()
	{
		const auto CloseExpectedPrimary = [ExpectedConnection, ExpectedToken, Reason]()
		{
			UGameNetConnection* Connection = ExpectedConnection.Get();
			if (!Connection || !TsRepClientStartupPolicy::CanCloseFailedPrimary(ExpectedToken,
				Connection->TsRepPrimarySessionToken, Connection->GetConnectionState() == USOCK_Closed)) return;
			Connection->RecordDisconnectIntent(*Reason, TEXT("FTsRepRunnable::FailClientSecondaryStartup"), false);
			Connection->Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, Reason));
		};
#if WITH_DEV_AUTOMATION_TESTS
		// The process acceptance case holds the already captured close while a real
		// successor primary connects in this client process. Only scheduling changes;
		// release and timeout both execute the unchanged exact-primary close predicate.
		FString RequestFile, ReleaseFile;
		if (Reason == TEXT("TsRep.SecondarySocketStartupFailed") &&
			FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")) &&
			FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceStartupSuccessorRace")) &&
			FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceStartupRaceRequestFile="), RequestFile) &&
			FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceStartupRaceReleaseFile="), ReleaseFile) &&
			!RequestFile.IsEmpty() && !ReleaseFile.IsEmpty())
		{
			const double Deadline = FPlatformTime::Seconds() + 60.0;
			UE_LOG(LogTsRepThread, Display,
				TEXT("TsRep.Acceptance.StartupRace phase=deferred failed_primary=%llu timeout_seconds=60"), ExpectedToken);
			FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda(
				[ExpectedConnection, ExpectedToken, CloseExpectedPrimary, RequestFile, ReleaseFile,
					Deadline, bTravelRequested = false, bTravelUnavailableLogged = false](float) mutable -> bool
				{
					if (!bTravelRequested && IFileManager::Get().FileExists(*RequestFile))
					{
						UGameNetConnection* Connection = ExpectedConnection.Get();
						UWorld* World = Connection ? Connection->GetWorld() : nullptr;
						APlayerController* Controller = World ? World->GetFirstPlayerController() : nullptr;
						int32 PrimaryPort = 0;
						if (Connection)
						{
							const auto RemoteAddress = Connection->GetRemoteAddr();
							if (RemoteAddress.IsValid() &&
								RemoteAddress->GetProtocolType() == FNetworkProtocolTypes::IPv6)
							{
								PrimaryPort = RemoteAddress->GetPort();
							}
						}
						if (Controller && PrimaryPort > 0 && PrimaryPort <= 65535)
						{
							bTravelRequested = true;
							// World->URL.ToString() appends the loaded map to host:port and
							// UE parses that as a package path. Travel to the exact primary
							// port using a bracketed numeric IPv6 authority instead.
							const FString Destination = FString::Printf(TEXT("[::1]:%d"), PrimaryPort);
							UE_LOG(LogTsRepThread, Display,
								TEXT("TsRep.Acceptance.StartupRace phase=travel_requested failed_primary=%llu destination=%s"),
								ExpectedToken, *Destination);
							Controller->ClientTravel(Destination, TRAVEL_Absolute);
						}
						else if (!bTravelUnavailableLogged)
						{
							bTravelUnavailableLogged = true;
							UE_LOG(LogTsRepThread, Warning,
								TEXT("TsRep.Acceptance.StartupRace phase=travel_unavailable failed_primary=%llu connection=%d world=%d primary_port=%d"),
								ExpectedToken, Connection ? 1 : 0, World ? 1 : 0, PrimaryPort);
						}
					}
					const bool bReleased = IFileManager::Get().FileExists(*ReleaseFile);
					const bool bExpired = FPlatformTime::Seconds() >= Deadline;
					if (!bReleased && !bExpired) return true;
					UGameNetConnection* Connection = ExpectedConnection.Get();
					const TCHAR* Disposition = !Connection ? TEXT("weak_connection_gone") :
						Connection->TsRepPrimarySessionToken != ExpectedToken ? TEXT("token_mismatch") :
						Connection->GetConnectionState() == USOCK_Closed ? TEXT("already_closed") : TEXT("eligible_close");
					CloseExpectedPrimary();
					UE_LOG(LogTsRepThread, Display,
						TEXT("TsRep.Acceptance.StartupRace phase=close_executed trigger=%s failed_primary=%llu disposition=%s"),
						bReleased ? TEXT("release_file") : TEXT("timeout"), ExpectedToken, Disposition);
					return false;
				}), 0.05f);
			return;
		}
#endif
		CloseExpectedPrimary();
	});
}

void FTsRepRunnable::PushInitRouterSocket(const FTsRepEndpointKey& Endpoint, const uint16 DSPort,
	UGameNetConnection* PrimaryConnection, const uint16 RouterPort)
{
	if (!BeginClientPrimarySession(PrimaryConnection)) return;
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (ClientPrimaryConnection != PrimaryConnection ||
		PrimaryConnection->TsRepPrimarySessionToken != ClientPrimarySessionToken) return;
	PendingInitRouterSocketDataList.Push(new FInitRouterSocketData{ Endpoint, DSPort,
		ClientSessionGeneration.Load(), ClientPrimarySessionToken, RouterPort });
}

void FTsRepRunnable::InitRouterSocket(const FTsRepEndpointKey& Endpoint, const uint16 DSPort,
	const uint32 ExpectedClientSessionGeneration, const uint64 ExpectedPrimarySessionToken, const uint16 RouterPort)
{
	check(!IsRunningDedicatedServer())
	IS_TS_REP_THREAD()
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (!TsRepClientStartupPolicy::CanApplySnapshot(ExpectedClientSessionGeneration, ExpectedPrimarySessionToken,
		ClientSessionGeneration.Load(), ClientPrimarySessionToken, bIncompatibleKickCommitted)) return;
	if (ClientSocket && ClientSocketPrimarySessionToken == ExpectedPrimarySessionToken &&
		ClientRouterPort == RouterPort &&
		TsRepClientStartupPolicy::CanReuseSocket(
			ServerEndpoint, FTsRep::Cache().ServerDSPort, Endpoint, DSPort)) return;
	// Replacing the destination under the same primary starts a new receipt namespace.
	// Outstanding reliable RPCs cannot be replayed into a fresh server receiver: an old
	// packet might already have executed while its ACK was lost. Fail this exact primary
	// before DestroyClientSocket can silently discard those obligations.
	if (ClientSocket && ClientSocketPrimarySessionToken == ExpectedPrimarySessionToken &&
		FTsRep::Cache().ReliableRPCs.NumPending() > 0)
	{
		FailClientSecondaryStartup(TEXT("TsRep.ReliableRPCRebindPending"));
		return;
	}
	if (ClientSocket) DestroyClientSocket();
	if (!Endpoint.IsValid(true) || DSPort == 0)
	{
		UE_LOG(LogTsRepThread, Error,
			TEXT("Rejected InitRouterSocket endpoint [%s] DS port [%u]; expected a valid IPv4 or IPv6 endpoint."),
			*Endpoint.ToString(), DSPort);
		FailClientSecondaryStartup(TEXT("TsRep.InvalidPrimaryEndpoint"));
		return;
	}
    if (Endpoint.IsIPv6() && !TsRepSocket::IsIPv6Enabled())
    {
        TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::UnsupportedFamily, TEXT("ipv6_deployment_gate"));
        FailClientSecondaryStartup(TEXT("TsRep.IPv6Disabled"));
        return;
    }
	// The immutable snapshot is the only source of the router endpoint; nothing is re-parsed
	// from a string and no address is re-derived from a port.
	ServerEndpoint = Endpoint;
	ClientRouterPort = RouterPort;
	ServerEndpointPrimarySessionToken = ExpectedPrimarySessionToken;
	ServerPort = Endpoint.Port;
	FTsRep::Cache().ServerDSPort = DSPort;
	FTsRep::Cache().CachedLastPacketID = 0;
	ReCreateClientSocket(ServerEndpoint, ServerEndpointPrimarySessionToken);
	ClientListenPort = 0;
}

bool FTsRepRunnable::CanSendClientMessage(
	const uint64 WireSessionId,
	const bool bAllowSessionless,
	const bool bAllowStaleReceive) const
{
	if (bPlayingReplay)
	{
		return false;
	}
	if (ClientSocket == nullptr || !TsRepClientStartupPolicy::CanUsePrimaryEndpoint(
		ClientSocketPrimarySessionToken, ClientPrimarySessionToken, bIncompatibleKickCommitted))
	{
		return false;
	}
	if (!bAllowStaleReceive &&
		FPlatformTime::Seconds() - FTsRep::Cache().ClientReceivedRawPacketTimeSeconds > GClientSocketReconnectionTimeoutSeconds)
	{
		// Should consider the client connection was lost, do not need to send.
		return false;
	}

	if (WireSessionId == 0 && !bAllowSessionless)
	{
		return false;
	}

	return RemoteServerAddress.IsValid() && ClientPlayerId.Load() != 0;
}

void FTsRepRunnable::FinalizeC2SDatagram(FTsRepWriter& Writer) const
{
	// Mirror of the S2C stamp in FTsRepWriter_BunchData::SerializePacketHeader, but for the C2S
	// router-message path: the CRC16 is a TRAILER (last 2 bytes) rather than a header field, and
	// presence is flagged by the high bit of byte 0 (RouterMsgType) instead of the bunch marker.
	// When tsrep.PacketCRC.Validate is off we leave the wire shape untouched (no flag bit, no
	// trailer) so a Validate-skew between client and DS never desyncs the header — the DS reads
	// presence from the flag bit, not from its own CVar. Byte 0 is always the RouterMsgType for
	// every C2S send path (the shared TsRepClientWire serializers write it first), so setting its
	// high bit is safe regardless of the caller. Compute the CRC
	// over the full pre-trailer buffer (RouterMsgType + DSPort + WaterMark + inner message body),
	// then append it. Must be called BEFORE SendTo and BEFORE ReliableRPCs.Track so the cached
	// resend buffer includes the trailer and replays it verbatim without re-stamping.
	if (!GTsRepPacketCRCValidate)
	{
		return;
	}
	uint8* Buf = Writer.GetBuffer();
	Buf[0] |= TSREP_ROUTERMSG_HASCRC_FLAG;
	const uint16 CRC16 = FTsRepUtils::ComputeDatagramCRC16(Buf, Writer.GetDataSize());
	Writer << CRC16;
}

int32 FTsRepRunnable::ClientSendMessage(
	const EClientSendMessageType Type,
	const uint16 InClientConnectionPort,
	const int32 Code,
	const FNetworkGUID InObjGUID,
	const FGuid& HandshakeChallenge,
	const uint64 EndpointRequestNonce,
	const FGuid& EndpointBootstrapSecret) const
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	return ClientSendMessageLocked(Type, InClientConnectionPort, Code, InObjGUID,
		HandshakeChallenge, EndpointRequestNonce, EndpointBootstrapSecret);
}

int32 FTsRepRunnable::ClientSendMessageLocked(
	const EClientSendMessageType Type,
	const uint16 InClientConnectionPort,
	const int32 Code,
	const FNetworkGUID InObjGUID,
	const FGuid& HandshakeChallenge,
	const uint64 EndpointRequestNonce,
	const FGuid& EndpointBootstrapSecret) const
{
	check(!IsRunningDedicatedServer())
	if ((Type == Msg_HandShake &&
			(!HandshakeChallenge.IsValid() || EndpointRequestNonce == 0)) ||
		(Type == Msg_Port &&
			(EndpointRequestNonce == 0 || !EndpointBootstrapSecret.IsValid())))
	{
		return 0;
	}

	FTsRepWriter TsRepWriter;
	const uint64 WireSessionId = Type == Msg_Port
		? 0
		: (Type == Msg_HandShake ? EndpointRequestNonce : ActiveWireSessionId.Load());
	// Port requests and exact proof retries are the way out of a silent route.
	// Their primary/socket identity guards still apply, but the last downstream
	// receive time cannot veto recovery precisely because the proof may be lost.
	if (!CanSendClientMessage(WireSessionId, Type == Msg_Port,
		Type == Msg_Port || Type == Msg_HandShake))
	{
		if (ClientSocket == nullptr)
		{
			UE_LOG(LogTsRepThread, Error, TEXT("Router not Initialized.(%d,%d,%d)"),
				Type, Code, InClientConnectionPort);
		}
		return 0;
	}
	const TsRepClientWire::FHeader Header{FTsRep::Cache().ServerDSPort, InClientConnectionPort,
		ClientPlayerId.Load(), WireSessionId, GIsWaterMarkEnabled ? FTsRep::Cache().ServerWatermark.Load() : uint8(0)};
	if (!TsRepClientWire::WriteControl(TsRepWriter, Header, Type, Code, InObjGUID,
		HandshakeChallenge, EndpointRequestNonce, EndpointBootstrapSecret)) return 0;
	FinalizeC2SDatagram(TsRepWriter);
#if WITH_DEV_AUTOMATION_TESTS
	if (ClientControlSendForTests)
	{
		return ClientControlSendForTests(Type);
	}
#endif
	int32 BytesSent;
	FTsRep::Instance().SendTo(ClientSocket, TsRepWriter.GetBuffer(), TsRepWriter.GetDataSize(), BytesSent, *RemoteServerAddress);
// Update client statistics.
	FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.ClientSentBytes += BytesSent;
	FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.ClientSentTimeSecond = FPlatformTime::Seconds();
	return BytesSent;
}

void FTsRepRunnable::UpdateBandwidthRates(double NowSeconds)
{
	check(!IsRunningDedicatedServer())

	// First call of the session: baseline the cumulative counters and the clock, emit no
	// rate yet (need at least one window of observation). LastBandwidthSampleTimeSeconds
	// starts at 0.0 and NowSeconds is always >> 0 once the engine clock is running.
	if (LastBandwidthSampleTimeSeconds <= 0.0)
	{
		LastBandwidthSampleReceivedBytes = ClientProfileInfo.ClientReceivedBytes;
		LastBandwidthSampleSentBytes     = ClientProfileInfo.ClientSentBytes;
		LastBandwidthSampleTimeSeconds   = NowSeconds;
		return;
	}

	const double Elapsed = NowSeconds - LastBandwidthSampleTimeSeconds;
	if (Elapsed < 1.0)
	{
		// Sample at most once per second; keep the previous rate in between so callers
		// reading the game-thread snapshot see a stable, non-zero value.
		return;
	}

	// Guard against divide-by-zero / negative (clock jitter) and counter regression
	// (absolute fields externally reset). Re-baseline silently on regression, matching
	// ClientSendReliabilityReport's wrap-around policy.
	const double SafeElapsed = FMath::Max(Elapsed, 1e-3);

	const uint64 RecvNow = ClientProfileInfo.ClientReceivedBytes;
	const uint64 SentNow = ClientProfileInfo.ClientSentBytes;
	const uint64 RecvDelta = RecvNow >= LastBandwidthSampleReceivedBytes ? RecvNow - LastBandwidthSampleReceivedBytes : 0;
	const uint64 SentDelta = SentNow >= LastBandwidthSampleSentBytes     ? SentNow - LastBandwidthSampleSentBytes     : 0;

	ClientProfileInfo.BytesReceivedPerSecond = static_cast<float>(static_cast<double>(RecvDelta) / SafeElapsed);
	ClientProfileInfo.BytesSentPerSecond     = static_cast<float>(static_cast<double>(SentDelta) / SafeElapsed);

	LastBandwidthSampleReceivedBytes = RecvNow;
	LastBandwidthSampleSentBytes     = SentNow;
	LastBandwidthSampleTimeSeconds   = NowSeconds;
}

#if !UE_BUILD_SHIPPING
// Telemetry-only uplink; compiled out of Shipping clients together with its single caller in
// FTsRepRunnable::Tick. Keep the two #if guards in sync.
int32 FTsRepRunnable::ClientSendReliabilityReport()
{
	check(!IsRunningDedicatedServer())

	// Compute deltas vs the last successful upload. Anything <= snapshot means the
	// counter wrapped around (impossible for uint64 in any realistic timeframe) or
	// the absolute fields were externally reset; in that case we re-baseline silently
	// rather than ship a giant negative number.
	const uint64 GapNow            = ClientProfileInfo.GapEventCount;
	const uint64 LargeGapNow       = ClientProfileInfo.LargeGapEventCount;
	const uint64 OutOfOrderNow     = ClientProfileInfo.OutOfOrderResentReceiveCount;
	const uint64 DeadlockNow       = ClientProfileInfo.DeadlockPreventionCount;
	const uint64 ExpectedNow       = ClientProfileInfo.ExpectedPacketCount;
	const uint64 MissingNow        = ClientProfileInfo.MissingPacketCount;

	// Obj-data retry outcome counters live on cross-thread atomics (written on the game thread at the
	// retry success/give-up sites). Snapshot them here on the rep thread.
	const uint64 ObjResolvedNow    = ObjDataResolvedAfterWaitCounter.Load();
	const uint64 ObjStaleNow        = ObjDataGaveUpStaleCounter.Load();
	const uint64 ObjUnresolvedNow   = ObjDataGaveUpUnresolvedCounter.Load();
	const uint64 ObjMaxWaitMsNow    = ObjDataMaxResolveWaitMsAtomic.Load();
	// Real-time loss gauge: absolute 0..100 (not a delta). Read from the per-packet-updated field.
	const uint8  RealTimeLossNow   = ClientProfileInfo.RealTimeLossPercent;

	const uint64 GapDelta        = GapNow        >= LastReportedGapEventCount                  ? GapNow        - LastReportedGapEventCount                  : 0;
	const uint64 LargeGapDelta   = LargeGapNow   >= LastReportedLargeGapEventCount             ? LargeGapNow   - LastReportedLargeGapEventCount             : 0;
	const uint64 OutOfOrderDelta = OutOfOrderNow >= LastReportedOutOfOrderResentReceiveCount   ? OutOfOrderNow - LastReportedOutOfOrderResentReceiveCount   : 0;
	const uint64 DeadlockDelta   = DeadlockNow   >= LastReportedDeadlockPreventionCount        ? DeadlockNow   - LastReportedDeadlockPreventionCount        : 0;
	const uint64 ExpectedDelta   = ExpectedNow   >= LastReportedExpectedPacketCount            ? ExpectedNow   - LastReportedExpectedPacketCount            : 0;
	const uint64 MissingDelta    = MissingNow    >= LastReportedMissingPacketCount             ? MissingNow    - LastReportedMissingPacketCount             : 0;
	const uint64 ObjResolvedDelta   = ObjResolvedNow   >= LastReportedObjDataResolvedAfterWait    ? ObjResolvedNow   - LastReportedObjDataResolvedAfterWait    : 0;
	const uint64 ObjStaleDelta      = ObjStaleNow      >= LastReportedObjDataGaveUpStale          ? ObjStaleNow      - LastReportedObjDataGaveUpStale          : 0;
	const uint64 ObjUnresolvedDelta = ObjUnresolvedNow >= LastReportedObjDataGaveUpUnresolved     ? ObjUnresolvedNow - LastReportedObjDataGaveUpUnresolved     : 0;
	// Max-wait is a high-water-mark, not a delta: report it whenever it grew since last upload.
	const uint64 ObjMaxWaitDelta    = ObjMaxWaitMsNow  >  LastReportedObjDataMaxResolveWaitMs      ? ObjMaxWaitMsNow  - LastReportedObjDataMaxResolveWaitMs      : 0;

	// The real-time loss gauge is an absolute value (not a delta): uplink whenever it changed, even
	// if no cumulative deltas did, so the server's max-aggregate tracks the current loss.
	const bool bGaugeChanged = (RealTimeLossNow != LastReportedRealTimeLossPercent);
	if (!bGaugeChanged
		&& (GapDelta | LargeGapDelta | OutOfOrderDelta | DeadlockDelta | ExpectedDelta | MissingDelta
			| ObjResolvedDelta | ObjStaleDelta | ObjUnresolvedDelta | ObjMaxWaitDelta) == 0)
	{
		// Nothing new to report; silent skip.
		return 0;
	}

	FTsRepWriter TsRepWriter;
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (!CanSendClientMessage(ActiveWireSessionId.Load()))
	{
		return 0;
	}
	const TsRepClientWire::FHeader Header{FTsRep::Cache().ServerDSPort, ServerPort.Load(),
		ClientPlayerId.Load(), ActiveWireSessionId.Load(), GIsWaterMarkEnabled ? FTsRep::Cache().ServerWatermark.Load() : uint8(0)};
	FTsRepClientReliabilityReport Report;
	Report.GapDelta = GapDelta; Report.LargeGapDelta = LargeGapDelta;
	Report.OutOfOrderDelta = OutOfOrderDelta; Report.DeadlockDelta = DeadlockDelta;
	Report.ExpectedDelta = ExpectedDelta; Report.MissingDelta = MissingDelta;
	Report.ObjResolvedDelta = ObjResolvedDelta; Report.ObjStaleDelta = ObjStaleDelta;
	Report.ObjUnresolvedDelta = ObjUnresolvedDelta; Report.ObjMaxWaitMs = ObjMaxWaitMsNow;
	Report.RealTimeLossPercent = RealTimeLossNow;
	if (!TsRepClientWire::WriteReliabilityReport(TsRepWriter, Header, Report)) return 0;

	FinalizeC2SDatagram(TsRepWriter);
	int32 BytesSent = 0;
	FTsRep::Instance().SendTo(ClientSocket, TsRepWriter.GetBuffer(), TsRepWriter.GetDataSize(), BytesSent, *RemoteServerAddress);
	if (BytesSent > 0)
	{
		// Commit the snapshot only on successful send so dropped sends retry next tick.
		LastReportedGapEventCount                = GapNow;
		LastReportedLargeGapEventCount           = LargeGapNow;
		LastReportedOutOfOrderResentReceiveCount = OutOfOrderNow;
		LastReportedDeadlockPreventionCount      = DeadlockNow;
		LastReportedExpectedPacketCount          = ExpectedNow;
		LastReportedMissingPacketCount           = MissingNow;
		LastReportedObjDataResolvedAfterWait     = ObjResolvedNow;
		LastReportedObjDataGaveUpStale           = ObjStaleNow;
		LastReportedObjDataGaveUpUnresolved      = ObjUnresolvedNow;
		LastReportedObjDataMaxResolveWaitMs      = ObjMaxWaitMsNow;
		LastReportedRealTimeLossPercent         = RealTimeLossNow;
		ClientProfileInfo.ClientSentBytes       += BytesSent;
		ClientProfileInfo.ClientSentTimeSecond   = FPlatformTime::Seconds();

		// First-success confirmation. Logged once per session at Log level so ops can grep
		// "Reliability uplink active" to verify the new uplink wired up correctly without
		// enabling Verbose (which would flood under any meaningful packet loss).
		if (!bClientReliabilityUplinkLogged)
		{
			bClientReliabilityUplinkLogged = true;
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Reliability][Client] Reliability uplink active (first report sent). Deltas: Gap=%llu LargeGap=%llu OOO=%llu Deadlock=%llu Expected=%llu Missing=%llu Bytes=%d"),
				GapDelta, LargeGapDelta, OutOfOrderDelta, DeadlockDelta, ExpectedDelta, MissingDelta, BytesSent);
		}
		else
		{
			UE_LOG(LogTsRepThread, Verbose,
				TEXT("[Reliability][Client] Reported deltas: Gap=%llu LargeGap=%llu OOO=%llu Deadlock=%llu Expected=%llu Missing=%llu (bytes=%d)"),
				GapDelta, LargeGapDelta, OutOfOrderDelta, DeadlockDelta, ExpectedDelta, MissingDelta, BytesSent);
		}
	}
	return BytesSent;
}
#endif // !UE_BUILD_SHIPPING

#if !UE_BUILD_SHIPPING
int32 FTsRepRunnable::ClientSendInvalidMessage(const FString& ErrorMessage) const
{
	check(!IsRunningDedicatedServer())
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (bPlayingReplay)
	{
		return 0;
	}
	if (ClientSocket == nullptr)
	{
		return 0;
	}
	FTsRepWriter TsRepWriter;
	TsRepWriter << kInvalidMessageType; // Invalid Message Type
	TsRepWriter << FTsRep::Cache().ServerDSPort;
	TsRepWriter << ErrorMessage;
	int32 BytesSent;
	FTsRep::Instance().SendTo(ClientSocket, TsRepWriter.GetBuffer(), TsRepWriter.GetDataSize(), BytesSent, *RemoteServerAddress);
	return BytesSent;
}
#endif // !UE_BUILD_SHIPPING

int32 FTsRepRunnable::ClientSendServerRPC(const uint16 InClientConnectionPort, const EClientSendMessageType RPCType, const FNetworkGUID InObjGUID, const uint16 InMsgId, const TArray<uint8>& InBuffer, const ETsRPCReliability InReliability)
{
	check(!IsRunningDedicatedServer())
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);

	FTsRepWriter TsRepWriter;
	if (!CanSendClientMessage(ActiveWireSessionId.Load()))
	{
		if (ClientSocket == nullptr)
		{
			UE_LOG(LogTsRepThread, Error, TEXT("Router not Initialized.(%d)"), InClientConnectionPort);
		}
		return 0;
	}
	const bool bReliable = (InReliability != ETsRPCReliability::Unreliable);
	const TsRepClientWire::FHeader Header{FTsRep::Cache().ServerDSPort, InClientConnectionPort,
		ClientPlayerId.Load(), ActiveWireSessionId.Load(), GIsWaterMarkEnabled ? FTsRep::Cache().ServerWatermark.Load() : uint8(0)};
	// Validate the complete datagram before reserving an ID. Rejected payloads must
	// not create a permanent hole in the server's contiguous receipt window.
	if (!TsRepClientWire::WriteRPC(TsRepWriter, Header, RPCType, InObjGUID, InMsgId,
		InReliability, bReliable ? REL_RPCID_TYPE(1) : REL_RPCID_TYPE(0), InBuffer)) return 0;

	// Stamp the C2S CRC16 trailer (and set the RouterMsgType flag bit) before the size check so the
	// check validates the final on-wire size, and before ReliableRPCs.Track below so the cached
	// resend buffer already contains the trailer and the resend path replays it verbatim.
	FinalizeC2SDatagram(TsRepWriter);

	if (!EnsureMsgf(TsRepClientWire::FitsPublicDatagram(TsRepWriter.GetDataSize(), TS_REP_MAX_BUFFER_SIZE_CS), TEXT("ObjGUID:%llu, MsgId:%d, BufferSize:%d, DataSize:%d."), InObjGUID.ObjectId, InMsgId, InBuffer.Num(), TsRepWriter.GetDataSize())) return 0;

	if (bReliable)
	{
		const REL_RPCID_TYPE RPCIDToAcked = FTsRep::Cache().ReliableRPCs.AllocateId();
		if (RPCIDToAcked == FTsRepReliableRpcTracker::InvalidId)
		{
			// Gameplay callers cannot retry an unqueued reliable call. Exhaustion or
			// a full bounded window therefore fails this session explicitly.
			FRPCPendingInfo Pending;
			FTsRep::Cache().ReliableRPCs.GetOldestPendingInfo(Pending);
			FailClientSecondaryStartup(FTsRep::Cache().ReliableRPCs.HasLifetimeFailure()
				? FString::Printf(TEXT("TsRep.ReliableRPCLifetimeExceeded ID[%u] MsgId[%u] total_tries[%d] age[%.3fs]"),
					Pending.Id, Pending.MsgId, Pending.TotalTryCount, Pending.AgeSeconds)
				: FString(FTsRep::Cache().ReliableRPCs.HasTerminalFailure()
					? TEXT("TsRep.ReliableRPCExhausted") : TEXT("TsRep.ReliableRPCWindowFull")));
			return 0;
		}
		bool bTracked = false;
		ON_SCOPE_EXIT
		{
			if (!bTracked)
			{
				FTsRep::Cache().ReliableRPCs.Release(RPCIDToAcked);
				// A released reservation leaves an ID hole. DestroyClientSocket resets the tracker
				// and revokes the wire before any subsequent gameplay call can allocate again.
				FailClientSecondaryStartup(TEXT("TsRep.ReliableRPCSerializationFailure"));
			}
		};
		TsRepWriter.Reset();
		if (!TsRepClientWire::WriteRPC(TsRepWriter, Header, RPCType, InObjGUID, InMsgId,
			InReliability, RPCIDToAcked, InBuffer))
		{
			// Only the fixed-width ID changed after successful preflight. Do not keep
			// this wire active if serialization nevertheless fails after reservation.
			return 0;
		}
		FinalizeC2SDatagram(TsRepWriter);
		TArray<uint8> BufferToCached;
		BufferToCached.Append(TsRepWriter.GetBuffer(), TsRepWriter.GetDataSize());
		// Retain before sending: failed sends still need retry, and an immediate ACK
		// must not race with Track and resurrect a completed call.
		FTsRep::Cache().ReliableRPCs.Track(RPCIDToAcked, BufferToCached, InMsgId);
		bTracked = true;
	}
	int32 BytesSent = 0;
	FTsRep::Instance().SendTo(ClientSocket, TsRepWriter.GetBuffer(), TsRepWriter.GetDataSize(), BytesSent, *RemoteServerAddress);
	if (BytesSent > 0)
	{
		// Stats.
		if (bReliable)
		{
			++ClientProfileInfo.ReliableRPCsCount;
		}
	}
	return BytesSent;
}

int32 FTsRepRunnable::ClientSendHeartbeat() const
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (ClientSocket == nullptr || !TsRepClientStartupPolicy::CanUsePrimaryEndpoint(
		ClientSocketPrimarySessionToken, ClientPrimarySessionToken, bIncompatibleKickCommitted))
	{
		return 0;
	}
	const uint64 WireSessionId = ActiveWireSessionId.Load();
	if (WireSessionId == 0)
	{
		return 0;
	}
	FTsRepWriter TsRepWriter;
	const TsRepClientWire::FHeader Header{FTsRep::Cache().ServerDSPort, ServerPort.Load(),
		ClientPlayerId.Load(), WireSessionId};
	if (!TsRepClientWire::WriteHeartbeat(TsRepWriter, Header)) return 0;

	FinalizeC2SDatagram(TsRepWriter);
	int32 BytesSent;
	FTsRep::Instance().SendTo(ClientSocket, static_cast<uint8*>(TsRepWriter.GetData()), TsRepWriter.GetDataSize(), BytesSent, *RemoteServerAddress);

	return BytesSent;
}

void FTsRepRunnable::HandleHelloFromServer(
	const uint16 InPort,
	const uint64 InRequestNonce,
	const uint8 InWatermark,
	const FGuid& Challenge)
{
	uint64 SocketGeneration = 0;
	{
		FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
		if (!TsRepClientStartupPolicy::CanUsePrimaryEndpoint(
			ClientSocketPrimarySessionToken, ClientPrimarySessionToken, bIncompatibleKickCommitted) ||
			ServerEndpointPrimarySessionToken != ClientPrimarySessionToken)
		{
			return;
		}
		if (!ClientEndpointHandshakeState.TryQueueChallenge(
			InRequestNonce, Challenge, SocketGeneration))
		{
			UE_LOG(LogTsRepThread, Verbose,
				TEXT("Ignored an unsolicited or stale primary-addressed endpoint challenge."));
			return;
		}
	}
	PendingServerHelloData.Push(new FClientSideHelloData {
		InPort, InRequestNonce, SocketGeneration, InWatermark, Challenge });
}

bool FTsRepRunnable::InstallEndpointBootstrapSecret(
	const FGuid& InBootstrapSecret)
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (bIncompatibleKickCommitted)
	{
		return false;
	}
	const bool bInstalled = ClientEndpointHandshakeState.InstallBootstrapSecret(InBootstrapSecret);
	if (bInstalled)
	{
		PendingWireSessionActivationId = 0;
		PendingWireSessionActivationSocketGeneration = 0;
		PendingWireSessionActivationGeneration = 0;
		// A new primary credential revokes every packet from the previous secondary endpoint before
		// any asynchronous cleanup or a fresh proof can run.
		ActiveWireSessionId.Store(0);
		ClientSessionGeneration.IncrementExchange();
		// Receive-format watchdogs are session-scoped. A predecessor's malformed datagrams must not
		// accumulate toward, or leave a one-shot kick armed for, the replacement credential.
		ConsecutiveCorruptMarkerCount = 0;
		bCorruptMarkerKickSent = false;
		ConsecutiveCRC16MismatchCount = 0;
		bCRC16BreakerTripped = false;
	}
	return bInstalled;
}

bool FTsRepRunnable::BeginClientPrimarySession(UGameNetConnection* PrimaryConnection)
{
	if (!PrimaryConnection || !PrimaryConnection->TsRepPrimarySessionToken) return false;
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	const uint64 IncomingToken = PrimaryConnection->TsRepPrimarySessionToken;
	if (IncomingToken < ClientPrimarySessionToken) return false;
	if (IncomingToken == ClientPrimarySessionToken) return ClientPrimaryConnection == PrimaryConnection;
#if WITH_DEV_AUTOMATION_TESTS
	const uint64 PreviousToken = ClientPrimarySessionToken;
#endif
	ClientPrimaryConnection = PrimaryConnection;
	ClientPrimarySessionToken = IncomingToken;
	bEverHandshakedThisPrimarySession = false;
	ClientRouterPort = 0;
#if WITH_DEV_AUTOMATION_TESTS
	if (FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")) &&
		FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceStartupSuccessorRace")))
	{
		UE_LOG(LogTsRepThread, Display,
			TEXT("TsRep.Acceptance.StartupRace phase=primary_begin previous_primary=%llu primary=%llu"),
			PreviousToken, IncomingToken);
	}
#endif
	TsRepClientStartupPolicy::ClearFailedHandshake(ClientEndpointHandshakeState);
	ClientPlayerId.Store(0);
	ActiveWireSessionId.Store(0);
	PendingWireSessionActivationId = 0;
	PendingWireSessionActivationSocketGeneration = 0;
	PendingWireSessionActivationGeneration = 0;
	ClientSessionGeneration.IncrementExchange();
	// A queued reconnect-failure UI callback belongs to the predecessor primary.
	// Its generation must be retired before this successor can be observed.
	FTsRep::Cache().ClientReconnectStateGeneration.IncrementExchange();
	bIncompatibleKickCommitted = false;
	ConsecutiveCorruptMarkerCount = 0;
	bCorruptMarkerKickSent = false;
	ConsecutiveCRC16MismatchCount = 0;
	bCRC16BreakerTripped = false;
	FTsRepUtils::ClearIncompatibleServerKickSent();
	return true;
}

bool FTsRepRunnable::TryCommitIncompatibleServerKick(
	const uint32 ExpectedClientSessionGeneration,
	const bool bRequireActiveWireSession)
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (!TsRepWireCompat::CanCommitDeferredIncompatibleKick(
			ExpectedClientSessionGeneration,
			ClientSessionGeneration.Load(),
			ActiveWireSessionId.Load(),
			bIncompatibleKickCommitted,
			bRequireActiveWireSession))
	{
		return false;
	}
	if (!FTsRepUtils::TryMarkIncompatibleServerKickSent())
	{
		return false;
	}
	bIncompatibleKickCommitted = true;
	return true;
}

bool FTsRepRunnable::IsDeferredClientPayloadSessionCurrent(
	const bool bReplay,
	const uint32 ExpectedClientSessionGeneration,
	const uint64 ExpectedWireSessionId) const
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	return TsRepWireCompat::IsDeferredClientPayloadSessionAccepted(
		bReplay,
		ExpectedClientSessionGeneration,
		ClientSessionGeneration.Load(),
		ExpectedWireSessionId,
		ActiveWireSessionId.Load());
}

bool FTsRepRunnable::IsDeferredClientPayloadGenerationCurrent(
	const bool bReplay,
	const uint32 ExpectedClientSessionGeneration) const
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	return TsRepWireCompat::IsDeferredClientPayloadGenerationAccepted(
		bReplay,
		ExpectedClientSessionGeneration,
		ClientSessionGeneration.Load(),
		ActiveWireSessionId.Load());
}

UObject* FTsRepRunnable::GetObjectFromNetGUID(const FNetworkGUID& InNetGUID)
{
	UObject* RetObj = nullptr;
	// Find in GuidCache.
	if (FTsRep::IsValid() && FTsRep::Cache().NetDriver)
	{
		RetObj = FTsRep::Cache().NetDriver->GetObject(InNetGUID.ObjectId);
	}
	return RetObj;
}

void FTsRepRunnable::HandleNetGUIDProcessing(uint16 OutDSPort, FNetworkGUID OutOuterNetGUID, FNetworkGUID OutNetGUID, FVector OutObjLocation, FRotator OutObjRotation, const FString& OutObjName)
{
	const FTsRepRunnable* Receiver = FTsRep::Thread()[ERepFun_Main];
	if (!Receiver) return;
	const uint32 ExpectedClientSessionGeneration = Receiver->GetClientSessionGeneration();
	FTsRep::Task().AddDelayTask([OutDSPort, OutNetGUID, OutOuterNetGUID, OutObjLocation, OutObjRotation, OutObjName, ExpectedClientSessionGeneration]()
	{
		TRACE_CPUPROFILER_EVENT_SCOPE(AddDelayTask001);
		if (auto* Main = FTsRep::Thread()[ERepFun_Main]; !Main || Main->GetClientSessionGeneration() != ExpectedClientSessionGeneration)
		{
			return;
		}
		bool bAcked;
		if (FTsRep::Instance().ClientTsRepNetGUID()->GetObjectFromNetGUID(OutDSPort, OutNetGUID))
		{
			// Already has this NetGUID.
			bAcked = true;
		}
		else
		{
			bAcked = FTsRep::Instance().ClientTsRepNetGUID()->HandleReaderData(OutDSPort, OutOuterNetGUID, OutNetGUID, OutObjLocation, OutObjRotation, OutObjName);
			if (!bAcked && OutDSPort == 0)
			{
				// Find Object in Local Environment.
				if (const auto FoundObject = GetObjectFromNetGUID(OutNetGUID))
				{
					// Fix it.
					FTsRep::Instance().ClientTsRepNetGUID()->CacheNetGUID(OutDSPort, OutNetGUID, FoundObject);
					bAcked = true;
					UE_LOG(LogTsRepThread, Log, TEXT("Fixed NetGUID[%llu] for %s."), OutNetGUID.ObjectId, *FoundObject->GetName());
				}
				else
				{
					UE_LOG(LogTsRepThread, Warning, TEXT("Fail to LoadObject for %llu."), OutNetGUID.ObjectId);
				}
			}
		}
		if (bAcked)
		{
			// If it's from OtherWorld, we need full data to acked.
			// Tell the server Acked.
			if (const int32 BytesSent = FTsRep::Thread()[ERepFun_Main]->ClientSendMessage(
				Msg_NetGUIDAck,
				FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
				OutDSPort,
				OutNetGUID
				);
				BytesSent > 0)
			{
				UE_LOG(LogTsRepThread, Log, TEXT("[NetGUID - Client] Sent [%d] bytes, tell the server that Client [%d] Acked NetGUID[%s, DSPort:%d]."),
					BytesSent,
					FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
					*OutNetGUID.ToString(),
					OutDSPort);
			}
			// Keep the engine GuidCache synchronized with objects resolved by TsRep.
			if (auto NetDriver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
				NetDriver && GIsNetDriverGUIDCacheFixEnabled)
			{
				if (auto GuidCache = NetDriver->GuidCache; GuidCache.IsValid())
				{
					if (UObject* FoundObj = FTsRep::Instance().ClientTsRepNetGUID()->GetObjectFromNetGUID(OutDSPort, OutNetGUID))
					{
						const TWeakObjectPtr<UObject> WeakFoundObj = MakeWeakObjectPtr(FoundObj);
						FNetworkGUID* ReverseNetGUID = GuidCache->NetGUIDLookup.Find(WeakFoundObj);
						const bool bHasValidReverseNetGUID = ReverseNetGUID && ReverseNetGUID->IsValid();
						if (FNetGuidCacheObject* ExistingCacheObject = GuidCache->ObjectLookup.Find(OutNetGUID))
						{
							UObject* ExistingObj = ExistingCacheObject->Object.Get();
							if (ExistingObj && ExistingObj != FoundObj)
							{
								UE_LOG(LogTsRepThread, Warning, TEXT("GuidCache conflict for NetGUID[%s]: existing Object[%s], TsRep Object[%s]."),
									*OutNetGUID.ToString(), *GetNameSafe(ExistingObj), *GetNameSafe(FoundObj));
							}
							else if (bHasValidReverseNetGUID && *ReverseNetGUID != OutNetGUID)
							{
								// Unreal and TsRep can legitimately assign different GUIDs to the same local object.
								// Keep the engine mapping authoritative and leave this TsRep GUID in the TsRep cache only.
							}
							else if (!ExistingObj && !OutNetGUID.IsDynamic() && ExistingCacheObject->PathName != FoundObj->GetFName())
							{
								UE_LOG(LogTsRepThread, Warning, TEXT("GuidCache path conflict for NetGUID[%s]: existing PathName[%s], TsRep Object[%s]."),
									*OutNetGUID.ToString(), *ExistingCacheObject->PathName.ToString(), *GetNameSafe(FoundObj));
							}
							else
							{
								if (!ExistingObj)
								{
									ExistingCacheObject->Object = WeakFoundObj;
									UE_LOG(LogTsRepThread, Log, TEXT("Repaired unresolved GuidCache entry NetGUID[%s] with Object[%s]."),
										*OutNetGUID.ToString(), *GetNameSafe(FoundObj));
								}
								if (!bHasValidReverseNetGUID)
								{
									GuidCache->NetGUIDLookup.FindOrAdd(WeakFoundObj) = OutNetGUID;
								}
							}
						}
						else if (!bHasValidReverseNetGUID)
						{
							GuidCache->NetGUIDLookup.Remove(WeakFoundObj);
							FNetGuidCacheObject CacheObject;
							CacheObject.PathName = FoundObj->GetFName();
							CacheObject.Object = WeakFoundObj;
							GuidCache->RegisterNetGUID_Internal(OutNetGUID, CacheObject);
							UE_LOG(LogTsRepThread, Log, TEXT("Registered NetGUID[%s] with Object[%s] in GuidCache."),
								*OutNetGUID.ToString(), *GetNameSafe(FoundObj));
						}
					}
				}
			}
		}
	}
#if !UE_BUILD_SHIPPING
	, FString::Printf(TEXT("HandleNetGUIDProcessing NetGUID:%s"), *OutNetGUID.ToString())
#endif
// GFrameCounter does not advance during MoviePlayer, so this game-thread handoff must use zero-frame delay.
	, 0
	);
}

bool FTsRepRunnable::ClientReceivePacketData(const int32 BytesReceived, uint8* Data, TArray<TSharedPtr<FClientSideObjData>>& OutReceivedObjDataList, TArray<TSharedPtr<FClientSideRawData>>& OutReceivedRawDataList, bool bReplay, bool bWithDebug, uint16 InDividedPacketID, uint32* OutAcceptedSessionGeneration)
{
	check(Data && BytesReceived)
	if (OutAcceptedSessionGeneration)
	{
		*OutAcceptedSessionGeneration = 0;
	}
	// Primary credential replacement and socket teardown take the same lock. Holding it for the live
	// parse makes session validation and every immediate side effect one atomic receive epoch.
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	auto QueueIncompatibleServerKick = [this](const uint32 AcceptedSessionGeneration)
	{
		FTsRepRunnable* ExpectedMainRunnable = this;
		AsyncTask(ENamedThreads::GameThread,
			[ExpectedMainRunnable, AcceptedSessionGeneration]()
			{
				if (!FTsRep::IsValid())
				{
					return;
				}
				FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
				if (!MainRunnable || MainRunnable != ExpectedMainRunnable ||
					MainRunnable->bPlayingReplay ||
					!MainRunnable->TryCommitIncompatibleServerKick(
						AcceptedSessionGeneration))
				{
					return;
				}
				// TryCommit releases ClientEndpointHandshakeMutex before logout can tear TsRep down.
				FTsRepUtils::ExecToGameInstance(
					TEXT("ClientReturnToMainMenu IncompatibleServer"));
			});
	};

	// Protect against accessing invalid socket/network state
	if (!bReplay && !IsBroadcastSocketAvailable())
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("ClientReceivePacketData called with invalid socket state, ignoring packet."));
		return false;
	}
	// Simulate data-plane loss before parsing can publish receipt/ACK state. Dropping decoded
	// payloads in ClientDispatchReceivedData falsely told the missing-packet detector that a
	// reliable RPC had arrived, so the server never resent it. Controls and heartbeats bypass
	// this parser; replay and already reassembled divided buffers must not get a second roll.
	if (!bReplay && InDividedPacketID == 0)
	{
		const FServerExecCmdData* DownloadLoss = DebugExecMap.Find(EServerExecCmdType::Exec_DownloadLoss100);
		const FServerExecCmdData* NetLoss = DebugExecMap.Find(EServerExecCmdType::Exec_NetLoss);
		if ((DownloadLoss && DownloadLoss->BoolValue) ||
			(NetLoss && NetLoss->NumberValue > 0.0 && FMath::RandRange(1, 100) <= NetLoss->NumberValue))
		{
			return false;
		}
	}
	uint64 ReceiptWireSessionId = 0;
	auto CommitPacketReceipt = [this, bReplay, &ReceiptWireSessionId](uint16 DividedID, uint16 PacketID, uint16 DataSize, EServerRawDataType Type)
	{
		// Follow both complete sequence streams, including property traffic. A new RPC
		// after a uint16 wrap must not collide with a receipt from the previous cycle.
		ClientRawRPCReceipts.Observe(ReceiptWireSessionId, PacketID);
		ClientDividedRPCReceipts.Observe(ReceiptWireSessionId, DividedID);
#if WITH_DEV_AUTOMATION_TESTS
		if (ClientPacketCommitForTests)
		{
			ClientPacketCommitForTests(DividedID, PacketID, DataSize, Type);
			return;
		}
#endif
		// Offline replay inspection may run on the game thread and needs no network
		// gap recovery. Keep the live stream/profile state owned by Main's rep thread.
		if (!bReplay) ProcessMissingBunchPacketIdCheck(DividedID, PacketID, DataSize, Type);
	};

	// Wire trace: log every incoming datagram BEFORE parsing. WireCRC here is over the exact bytes
	// received; it matches the server's [WireTrace][Server][SendBuffer] WireCRC for the same datagram
	// (router relays the payload verbatim). bReplay feeds reassembled/replay buffers through the same
	// path, so tag the source to avoid confusing a real-time datagram with a recovered one.
	if (GTsRepWireTraceEnabled)
	{
		UE_LOG(LogTsRepThread, Log, TEXT("[WireTrace][Client][Recv] Source=%s InDividedPacketID=%u %s"),
			bReplay ? TEXT("Replay/Recovered") : TEXT("RealTime"),
			(uint32)InDividedPacketID,
			*FTsRepUtils::DescribeDatagram(Data, BytesReceived));
	}

	FTsRepReader_BunchData PacketReader(Data, BytesReceived, false);

	ETsRepPacketKind PacketKind;
	uint16 DividedPacketsID;
	uint8 DividedPacketsPosition;
	uint8 DividedPacketsCount;
	uint16 FullPacketCRC16;
	bool bHasCRC;
	uint64 WireSessionId = 0;
	bool bHasWireSession = false;
	PacketReader.ExtractPacketHeader(
		PacketKind,
		WireSessionId,
		bHasWireSession,
		DividedPacketsID,
		DividedPacketsPosition,
		DividedPacketsCount,
		FullPacketCRC16,
		bHasCRC);

	// A corrupt marker that is neither Full nor Divided means we cannot
	// trust any subsequent byte in this datagram. Drop it outright instead of parsing the
	// next byte as a bunch Type — that would desync the stream and process garbage as a
	// real bunch. ExtractPacketHeader already skipped the divided-field reads in this case.
	// A truncated packet header (datagram shorter than the marker/divided/CRC fields) also
	// lands here: the OOB guard zero-fills the marker and fields, which decodes as a
	// harmless-looking Full packet with no CRC — indistinguishable from a clean empty datagram
	// by PacketKind/GetSizeLeft() alone, so only HasReadError() can catch it. Same drop and
	// same corrupt-marker watchdog, so a systemic truncated stream still kicks to login.
	if (PacketReader.HasReadError() || IsCorruptPacketKind(PacketKind))
	{
		// This is the exact assert the user hit. Always dump the full datagram (CRC + hex head +
		// decoded headers) unconditionally — not gated on GTsRepWireTraceEnabled — because by the
		// time we know it's corrupt the datagram is about to be dropped and lost. The CRC lets you
		// grep the server's SendBuffer/ServerSend log: if it matches a server WireCRC, the server
		// serialized these bytes (bug is server-side / in FTsRepWriter_BunchData composition); if it
		// matches no server line, the corruption happened in transit or during reassembly.
		UE_LOG(LogTsRepThread, Error,
			TEXT("[WireTrace][Client][CORRUPT] PacketKind=%u (expected Full=0 or Divided=1) Source=%s InDividedPacketID=%u — dropping. %s"),
			(uint32)static_cast<uint8>(PacketKind),
			bReplay ? TEXT("Replay/Recovered") : TEXT("RealTime"),
			(uint32)InDividedPacketID,
			*FTsRepUtils::DescribeDatagram(Data, BytesReceived));

		// Kick-to-login watchdog. A corrupt marker means the client cannot parse this server's wire
		// format at all — almost always an OLD-version server that predates the current header layout, so
		// EVERY datagram arrives as corrupt and the session is unusable (NetGUID acks starve, TickReliable
		// "gave up limit" loops forever). Unlike a CRC mismatch there is no valid header to fall back on, so
		// the only sane recovery is to abandon the session. After GTsRepCorruptMarkerKickThreshold
		// consecutive corrupt markers with no good packet in between, return the player to login. A
		// threshold <= 0 disables the kick (drop corrupt packets forever). The good-packet path resets
		// ConsecutiveCorruptMarkerCount, so transient corruption never accumulates to the threshold.
		if (!bReplay)
		{
			++ConsecutiveCorruptMarkerCount;
			if (GTsRepCorruptMarkerKickThreshold > 0 && !bCorruptMarkerKickSent &&
				ConsecutiveCorruptMarkerCount >= (uint32)GTsRepCorruptMarkerKickThreshold)
			{
			const uint32 AcceptedSessionGeneration = ClientSessionGeneration.Load();
			bCorruptMarkerKickSent = true; // one-shot: don't queue the kick on every subsequent corrupt packet
			UE_LOG(LogTsRepThread, Error,
				TEXT("[WireTrace][Client][CORRUPT] %u consecutive corrupt markers — the server's wire format is ")
				TEXT("incompatible with this client (likely an old server binary). Returning player to login."),
				ConsecutiveCorruptMarkerCount);
				QueueIncompatibleServerKick(AcceptedSessionGeneration);
			}
		}
		return false;
	}

	// Reconnect is a hard receive epoch. Live datagrams from the previous endpoint may still be in
	// the socket or network after the new proof succeeds; accept only the authenticated request nonce
	// installed for the current route. Replay data is intentionally session-less and never arrives
	// from the live broadcast socket.
	if (!bReplay)
	{
		const uint64 ExpectedWireSessionId = ActiveWireSessionId.Load();
		if (ExpectedWireSessionId == 0)
		{
			UE_LOG(LogTsRepThread, VeryVerbose,
				TEXT("[WireSession][Client] Dropping gameplay packet while endpoint proof is pending."));
			return false;
		}
		if (!bHasWireSession)
		{
			UE_LOG(LogTsRepThread, Error,
				TEXT("[WireSession][Client] Live packet has no wire-session stamp. The server is incompatible; dropping packet."));
			if (!bCorruptMarkerKickSent)
			{
				const uint32 AcceptedSessionGeneration = ClientSessionGeneration.Load();
				bCorruptMarkerKickSent = true;
				QueueIncompatibleServerKick(AcceptedSessionGeneration);
			}
			return false;
		}
		if (!TsRepWireCompat::IsDataPacketSessionAccepted(
				false, bHasWireSession, WireSessionId, ExpectedWireSessionId))
		{
			UE_LOG(LogTsRepThread, VeryVerbose,
				TEXT("[WireSession][Client] Dropping stale packet for session[%llu]; active session is[%llu]."),
				WireSessionId, ExpectedWireSessionId);
			return false;
		}
	}

	if (PacketKind == ETsRepPacketKind::Divided)
	{
		SIZE_T NewBlockDataSize = PacketReader.GetSizeLeft();
		void* NewBlock = PacketReader.FetchData();
		const bool bFragmentAccepted = FTsRep::Instance().TsRepDividedPacketManager.Add(
			WireSessionId,
			bHasWireSession,
			DividedPacketsID,
			DividedPacketsPosition,
			DividedPacketsCount,
			NewBlock,
			NewBlockDataSize,
			FullPacketCRC16,
			bHasCRC);
		if (!bFragmentAccepted)
		{
			// Unknown Error Occured, just remove it.
			// Use DividedPacketsID (from the packet header), NOT InDividedPacketID (the function
			// parameter, which is 0 on the real-time receive path). Otherwise Remove() drops a
			// non-existent entry and orphans the failed packet in the manager, and the
			// Disorder...() back-off targets the wrong ID.
			FTsRep::Instance().TsRepDividedPacketManager.Remove(DividedPacketsID);
			// We should also mark the cached divided PacketID as missing.
			FTsRep::Cache().DisorderCachedLastDividedPacketID(DividedPacketsID);
		}
		FMemory::Free(NewBlock);
		UE_LOG(LogTsRepThread, Log, TEXT("[Divided - Packets] DividedPacketsID:%d, DividedPacketsPosition:%d/%d, Size:%llu."), DividedPacketsID, DividedPacketsPosition, DividedPacketsCount, NewBlockDataSize);
		if (bFragmentAccepted && !bReplay && OutAcceptedSessionGeneration)
		{
			*OutAcceptedSessionGeneration = ClientSessionGeneration.Load();
		}
		return bFragmentAccepted;
	}

	// PacketKind == Full. The reader is now positioned at the payload (marker + CRC16 consumed), so
	// GetSizeLeft() is exactly the checksummed payload size and GetCurrentData() its start. When
	// tsrep.PacketCRC.Validate is on, recompute the CRC16 and compare with the value carried in the header.
	// This covers BOTH real single datagrams and recovered divided packets (GetFullPacketData re-emits the
	// server CRC into a Full header), giving one unified whole-message integrity gate. A mismatch means the
	// payload is corrupt — parsing its bunches would feed garbage into the stream — so drop it when
	// tsrep.PacketCRC.Enforce is on. If Validate is off we skip the recompute entirely (zero cost).
	// Verify only when BOTH the receiver wants to (tsrep.PacketCRC.Validate) AND the sender actually
	// included a CRC (bHasCRC — the flag bit in the marker). If the sender omitted it (its CRC was disabled,
	// or it predates the field), there is nothing to check: skip silently rather than compare against a
	// phantom 0, which would otherwise mismatch every packet. This is the self-describing property that
	// makes the wire safe against a Validate-skew between the two ends.
	if (GTsRepPacketCRCValidate && bHasCRC)
	{
		const SIZE_T FullPayloadSize = PacketReader.GetSizeLeft();
		const uint16 ActualFullCRC16 = FTsRepUtils::ComputeDatagramCRC16(PacketReader.GetCurrentData(), FullPayloadSize);
		if (ActualFullCRC16 != FullPacketCRC16)
		{
			// Advance the consecutive-mismatch counter and decide whether the circuit breaker has tripped.
			// The breaker fails open on SYSTEMIC mismatch (version-skewed/misconfigured server) so we don't
			// drop every packet forever and starve NetGUID acks. threshold<=0 disables it (strict enforce).
			++ConsecutiveCRC16MismatchCount;
			const bool bBreakerEnabled = GTsRepPacketCRCBreakerThreshold > 0;
			if (bBreakerEnabled && !bCRC16BreakerTripped &&
				ConsecutiveCRC16MismatchCount >= (uint32)GTsRepPacketCRCBreakerThreshold)
			{
				bCRC16BreakerTripped = true;
				UE_LOG(LogTsRepThread, Error,
					TEXT("[WireTrace][Client][CRC16] CIRCUIT BREAKER TRIPPED after %u consecutive mismatches — ")
					TEXT("failing OPEN (processing packets despite CRC mismatch) to avoid starving NetGUID acks. ")
					TEXT("This almost always means the SERVER predates the CRC16 wire field or has a mismatched ")
					TEXT("tsrep.PacketCRC config. A later CRC success will re-arm enforcement."),
					ConsecutiveCRC16MismatchCount);
			}

			// Drop only while enforcing AND the breaker has not tripped. Once tripped (or when Enforce is
			// off) we fall through and process the packet.
			const bool bShouldDrop = GTsRepPacketCRCEnforce && !bCRC16BreakerTripped;
			UE_LOG(LogTsRepThread, Error,
				TEXT("[WireTrace][Client][CRC16] MISMATCH Expected[0x%04X] Actual[0x%04X] PayloadSize[%llu] Source=%s InDividedPacketID=%u Consecutive=%u — %s %s"),
				(uint32)FullPacketCRC16, (uint32)ActualFullCRC16, (uint64)FullPayloadSize,
				bReplay ? TEXT("Replay/Recovered") : TEXT("RealTime"),
				(uint32)InDividedPacketID,
				ConsecutiveCRC16MismatchCount,
				bShouldDrop ? TEXT("dropping (tsrep.PacketCRC.Enforce 1)")
					: (bCRC16BreakerTripped ? TEXT("processing anyway (breaker open)") : TEXT("processing anyway (tsrep.PacketCRC.Enforce 0)")),
				*FTsRepUtils::DescribeDatagram(Data, BytesReceived));
			if (bShouldDrop)
			{
				return false;
			}
		}
		else if (ConsecutiveCRC16MismatchCount > 0 || bCRC16BreakerTripped)
		{
			// A good packet: reset the streak and re-arm the breaker so genuine corruption on a healthy
			// connection is still enforced.
			if (bCRC16BreakerTripped)
			{
				UE_LOG(LogTsRepThread, Log,
					TEXT("[WireTrace][Client][CRC16] Circuit breaker RE-ARMED after a valid CRC (had %u consecutive mismatches)."),
					ConsecutiveCRC16MismatchCount);
			}
			ConsecutiveCRC16MismatchCount = 0;
			bCRC16BreakerTripped = false;
		}
	}

	// Authenticate the session and verify the wire CRC before expanding a full
	// payload. The reader borrows its buffer only until the staged parse commits.
	const void* BunchStream = PacketReader.GetCurrentData();
	SIZE_T BunchStreamSize = PacketReader.GetSizeLeft();
	TsRepPacketCompression::FBlock Expanded;
	if (TsRepPacketCompression::IsEncoded(BunchStream, BunchStreamSize))
	{
		if (bReplay || InDividedPacketID != 0 || !bHasWireSession) return false;
		BunchStreamSize = TsRepPacketCompression::Decode(BunchStream, BunchStreamSize, Expanded);
		if (!BunchStreamSize) return false;
		BunchStream = Expanded.Data;
	}
	FTsRepReader_BunchData BunchDataReader(BunchStream, BunchStreamSize, false);

	// Separate Bunches from a Packet.
	int32 BunchCount = 0;
	bool bHasReliable = false;
	bool bParsedAnyBunch = false;
	// Set true if the bunch loop bailed on a desync (size overrun). Used after the loop to tell a clean
	// Full parse (which resets the incompatible-server watchdog) from a parse failure (which already
	// incremented it inside the loop).
	bool bBunchDesync = false;
	// A Full datagram is one transaction. Do not publish a valid prefix, advance reliability state,
	// or mutate NetGUID/RPC control state until every bunch boundary has parsed.
	TArray<TSharedPtr<FClientSideObjData>> StagedReceivedObjDataList;
	TArray<TSharedPtr<FClientSideRawData>> StagedReceivedRawDataList;
	TArray<TFunction<void()>> DeferredCommitActions;
	while (BunchDataReader.GetSizeLeft() > 0)
	{
		EServerRawDataType RawDataType;
		uint16 BunchDataSize;
		uint16 BunchPacketID;
		BunchDataReader.ExtractBunchHeader(RawDataType, BunchDataSize, BunchPacketID);

		// Validate the claimed payload size against the bytes actually remaining AFTER
		// the bunch header was consumed. The previous check captured GetSizeLeft() before
		// ExtractBunchHeader (so it still included the 2-5 header bytes), making the bound
		// too lenient: a truncated/corrupt last bunch whose claimed BunchDataSize exceeded
		// the real remaining payload — but fit within that pre-extraction figure — would
		// pass, then drive an out-of-bounds read through the per-bunch reader (constructed
		// below with Size = BunchDataSize) and through Jump() (which has no bounds check).
		//
		// A truncated header itself (e.g. exactly 1 byte left when BunchDataSize needs 2) is a
		// separate failure this size comparison alone cannot see: the OOB guard inside
		// FTsRepReader::operator<< zero-fills BunchDataSize and clamps Pos to Size, so
		// BunchDataSizeLeft reads back as 0 and "0 <= 0" passes even though the header was never
		// actually read — silently classifying a truncated final bunch as clean. HasReadError()
		// is the only way to catch that case.
		const SIZE_T BunchDataSizeLeft = BunchDataReader.GetSizeLeft();
		if (BunchDataReader.HasReadError() || !Ensure(BunchDataSize <= BunchDataSizeLeft))
		{
			// Bunch desync: the claimed payload overruns what remains. This is a receive-path parse failure
			// of the same class as a corrupt marker — the buffer cannot be trusted from here on. On a
			// healthy connection this is rare and interspersed with good packets; a SYSTEMIC run (every
			// reassembled/real-time packet desyncs) means the client and server disagree on the wire layout
			// (e.g. an incompatible/old server), so feed the same kick-to-login watchdog and abandon the
			// session rather than spin forever. The clean-parse path at the end of the bunch loop resets the
			// counter, so transient desync never accumulates to the threshold.
			bBunchDesync = true;
			if (!bReplay)
			{
				++ConsecutiveCorruptMarkerCount;
				if (GTsRepCorruptMarkerKickThreshold > 0 && !bCorruptMarkerKickSent &&
					ConsecutiveCorruptMarkerCount >= (uint32)GTsRepCorruptMarkerKickThreshold)
				{
				const uint32 AcceptedSessionGeneration = ClientSessionGeneration.Load();
				bCorruptMarkerKickSent = true;
				UE_LOG(LogTsRepThread, Error,
					TEXT("[WireTrace][Client][DESYNC] %u consecutive receive parse failures (bunch size overrun) — ")
					TEXT("the server's wire format is incompatible with this client. Returning player to login."),
					ConsecutiveCorruptMarkerCount);
					QueueIncompatibleServerKick(AcceptedSessionGeneration);
				}
			}
			break;
		}

		bParsedAnyBunch = true;
		if (FTsRepUtils::IsReliableType(RawDataType))
		{
			bHasReliable = true;
		}

		void* BunchData = BunchDataReader.GetCurrentData();

		// The validated bunch lies in the packet or the stack expansion block.
		// Only the staged objects need owned copies, made by their constructors.
		FTsRepReader_ServerSideData ServerSideDataReader(BunchData, BunchDataSize, false);

		// Point To Next Bunch.
		BunchDataReader.Jump(BunchDataSize);

		if (!bReplay)
		{
			if (InDividedPacketID > 0)
			{
				// A divided inner packet ID exists only for reliable bunches.
				if (BunchPacketID > 0)
				{
					DeferredCommitActions.Add(
						[CommitPacketReceipt, BunchPacketID, BunchDataSize, RawDataType]()
						{
							CommitPacketReceipt(
								0, BunchPacketID, BunchDataSize, RawDataType);
						});
				}
			}
			else
			{
				DeferredCommitActions.Add(
					[CommitPacketReceipt, BunchPacketID, BunchDataSize, RawDataType]()
					{
						CommitPacketReceipt(
							0, BunchPacketID, BunchDataSize, RawDataType);
					});
			}
		}

		if (GIsTsRepThreadDebugEnabled || GIsObjSpecifyBufferDebugEnabled || bWithDebug)
		{
			// Use direct int cast instead of UEnum::GetValueAsString to avoid string conversion crashes
			UE_LOG(LogTsRepThread, Log, TEXT("[Bunch %d RawData][Type:%d][PacketID:%d] received [%d/%d] bytes data From TsRepThread."),
				BunchCount++,
				static_cast<int32>(RawDataType),
				BunchPacketID,
				BunchDataSize,
				BytesReceived);
		}

#if UE_EDITOR
		if (GIsTsRepThreadStatEnabled)
		{
			FTsRepStatUtils::UpdateReceivedRecordCount(UEnum::GetValueAsString(RawDataType).Replace(TEXT("EServerRawDataType::DataType_"), TEXT("")));
		}
#endif
		switch (RawDataType)
		{
		case EServerRawDataType::DataType_ObjSpecify:
		case EServerRawDataType::DataType_ObjSpecify_Reliable:
		case EServerRawDataType::DataType_ObjSpecify1B:
		case EServerRawDataType::DataType_ObjSpecify1B_Reliable:
		case EServerRawDataType::DataType_ObjSpecify2B:
		case EServerRawDataType::DataType_ObjSpecify2B_Reliable:
			{
				// Data that Bound to UObject.
				uint16 FromDSPort;
				FNetworkGUID ActorGUID;
				if (RawDataType == EServerRawDataType::DataType_ObjSpecify1B ||
					RawDataType == EServerRawDataType::DataType_ObjSpecify1B_Reliable)
				{
					ServerSideDataReader.ExtractData1B(FromDSPort, ActorGUID);
				}
				else if (RawDataType == EServerRawDataType::DataType_ObjSpecify2B ||
					RawDataType == EServerRawDataType::DataType_ObjSpecify2B_Reliable)
				{
					ServerSideDataReader.ExtractData2B(FromDSPort, ActorGUID);
				}
				else
				{
					ServerSideDataReader.ExtractData(FromDSPort, ActorGUID);
				}
				if (FromDSPort > 0 &&
					FromDSPort == FTsRep::Cache().ServerDSPort)
				{
					// Discard.
					UE_LOG(LogTsRepThread, Error, TEXT("%s Discarding Buffer for Wrong FromDSPort (%d == %d), ActorGUID %llu"),
						ANSI_TO_TCHAR(__FUNCTION__), FromDSPort, FTsRep::Cache().ServerDSPort, ActorGUID.ObjectId);
					break;
				}
				// Protocol v2 always consumes the diagnostic FString. The local CVar controls
				// only whether the parsed text is retained for logs and retry diagnostics.
				FString WireDebugInfo;
				ServerSideDataReader << WireDebugInfo;
				if (ServerSideDataReader.HasReadError())
				{
					bBunchDesync = true;
					break;
				}
				FString DebugInfo;
				if (GIsObjSpecifyBufferDebugEnabled)
				{
					DebugInfo = MoveTemp(WireDebugInfo);
				}
				if (GIsTsRepThreadDebugEnabled || GIsObjSpecifyBufferDebugEnabled)
				{
					UE_LOG(LogTsRepThread, Log, TEXT("%s [DSPort: %d, Object: NetGUID(%u)] received [%d] bytes data From TsRepThread.%s"),
					   ANSI_TO_TCHAR(__FUNCTION__),
					   FromDSPort,
					   ActorGUID.ObjectId,
					   BytesReceived,
					   *DebugInfo);
				}
				// Kept unconditional on purpose: unlike the logs above, DebugInfo also reaches the
				// ungated serialization-failure UE_LOG(Error) in ClientExecReceivedObjSpecificData
				// and the resolve-timeline give-up snapshot (GObjSpecificDataResolveDiagEnabled
				// defaults on). Both run in Shipping here (USE_LOGGING_IN_SHIPPING=1), and knowing a
				// corrupt/unresolved payload arrived as a divided fragment is the point of the tag.
				// Appended directly rather than via FString::Printf to avoid a temporary per fragment.
				if (InDividedPacketID)
				{
					DebugInfo.Append(TEXT("[DividedPacketID]:"));
					DebugInfo.AppendInt(InDividedPacketID);
				}
				const SIZE_T RawDataSize = ServerSideDataReader.GetSizeLeft();
				if (!RawDataSize || !ServerSideDataReader.CanRead(RawDataSize))
				{
					bBunchDesync = true;
					break;
				}
				StagedReceivedObjDataList.Push(MakeShared<FClientSideObjData>(
					FromDSPort, BunchPacketID, ActorGUID, ServerSideDataReader.GetCurrentData(),
					RawDataSize, RawDataType, DebugInfo, WireSessionId));
			}
			break;
		case EServerRawDataType::DataType_Global:
		case EServerRawDataType::DataType_PlayerSpecify:
		case EServerRawDataType::DataType_PlayerSpecify_Reliable:
		{
			const auto RawDataSize = ServerSideDataReader.GetSizeLeft();
			if (RawDataSize == 0 || RawDataSize > kMaxUDPPacketSize)
			{
				UE_LOG(LogTsRepThread, Error, TEXT("%s Invalid RawDataSize: %llu, Type:%d"),
					ANSI_TO_TCHAR(__FUNCTION__), RawDataSize, static_cast<int32>(RawDataType));
				break;
			}
			StagedReceivedRawDataList.Push(MakeShared<FClientSideRawData>(
				BunchData, RawDataSize, RawDataType, BunchPacketID, WireSessionId));
			break;
		}
		case EServerRawDataType::DataType_NetGUID:
			{
				auto RawDataSize = ServerSideDataReader.GetSizeLeft();
				auto NewBlock = ServerSideDataReader.FetchData();
				INC_MEMORY_STAT_BY(STAT_TsRepThread_Memory5, FMemory::GetAllocSize(NewBlock))
				uint16 OutDSPort;
				FNetworkGUID OutOuterNetGUID;
				FNetworkGUID OutNetGUID;
				FVector OutObjLocation;
				FRotator OutObjRotation;
				FString OutObjName;
				if (!IsRunningDedicatedServer() && // Don't need to run on the Server.
					FTsRep::Instance().ClientTsRepNetGUID()->Read(static_cast<uint8*>(NewBlock), RawDataSize, OutDSPort, OutOuterNetGUID, OutNetGUID, OutObjLocation, OutObjRotation, OutObjName))
				{
					DeferredCommitActions.Add(
						[OutDSPort, OutOuterNetGUID, OutNetGUID, OutObjLocation, OutObjRotation, OutObjName]()
						{
							FTsRepRunnable::HandleNetGUIDProcessing(
								OutDSPort, OutOuterNetGUID, OutNetGUID,
								OutObjLocation, OutObjRotation, OutObjName);
						});
				}
				DEC_MEMORY_STAT_BY(STAT_TsRepThread_Memory5, FMemory::GetAllocSize(NewBlock))
				FMemory::Free(NewBlock);
				break;
			}
		case EServerRawDataType::DataType_DebugMessageS2C:
			{
				uint64 MessageCode;
				ServerSideDataReader << MessageCode;
				UE_LOG(LogTsRepThread, Log, TEXT("%s Received Debug Message from the Server: %llu."),
					   ANSI_TO_TCHAR(__FUNCTION__),
					   MessageCode);
				break;
			}
		case EServerRawDataType::DataType_DeNetGUID:
			{
				uint16 OutFromDSPort;
				ServerSideDataReader << OutFromDSPort;
				FNetworkGUID OutNetGUID;
				ServerSideDataReader << OutNetGUID;
				const uint32 AcceptedSessionGeneration = ClientSessionGeneration.Load();
				DeferredCommitActions.Add([OutFromDSPort, OutNetGUID, AcceptedSessionGeneration,
					AcceptedWireSessionId = WireSessionId, bPayloadIsReplay = bReplay]()
				{
					if (OutNetGUID == FTsRep::Cache().AnyNetGUID)
					{
						// Means to remove all from this DSPort.
						FTsRep::Instance().ClientTsRepNetGUID()->RemoveAllForSession(
							OutFromDSPort, AcceptedSessionGeneration,
							AcceptedWireSessionId, bPayloadIsReplay);
					}
					else
					{
						// Need to Clear / Destroy Actor.
						FTsRep::Instance().ClientTsRepNetGUID()->RemoveForSession(
							OutFromDSPort, OutNetGUID, AcceptedSessionGeneration,
							AcceptedWireSessionId, bPayloadIsReplay);
					}
				});
				break;
			}
		case EServerRawDataType::DataType_ServerRPCAcked:
		case EServerRawDataType::DataType_ObjServerRPCAcked:
			{
				if (BunchDataSize != sizeof(uint16) + sizeof(REL_RPCID_TYPE))
				{
					bBunchDesync = true;
					break;
				}
				uint16 OutMsgId = 0;
				ServerSideDataReader << OutMsgId;
				REL_RPCID_TYPE RPCIDPendingAcked = 0;
				ServerSideDataReader << RPCIDPendingAcked;
				if (ServerSideDataReader.HasReadError() || RPCIDPendingAcked == 0)
				{
					bBunchDesync = true;
					break;
				}

				DeferredCommitActions.Add([RawDataType, OutMsgId, RPCIDPendingAcked]()
				{
					FTsRep::Cache().ReliableRPCs.Acknowledge(RPCIDPendingAcked);

					UE_LOG(LogTsRepThread, VeryVerbose, TEXT("%s %s for MsgId:%d, RPCID:%u"),
						TEXT("ClientReceivePacketData"),
						*UEnum::GetValueAsString(RawDataType),
						OutMsgId, RPCIDPendingAcked);
				});
				break;
			}
		default:
			if (FServerRawDataTypeHelper_IsRPC(RawDataType))
			{
				if (GIsTsRepThreadDebugEnabled)
				{
					UE_LOG(LogTsRepThread, Log, TEXT("%s [RPC Data, Type:%d] received [%d] bytes data From TsRepThread."),
					   ANSI_TO_TCHAR(__FUNCTION__), static_cast<int32>(RawDataType), BytesReceived);
				}
				const auto RawDataSize = ServerSideDataReader.GetSizeLeft();
				if (RawDataSize == 0 || RawDataSize > kMaxUDPPacketSize)
				{
					UE_LOG(LogTsRepThread, Error, TEXT("%s Invalid RPC RawDataSize: %llu, Type:%d"),
						ANSI_TO_TCHAR(__FUNCTION__), RawDataSize, static_cast<int32>(RawDataType));
					break;
				}
				StagedReceivedRawDataList.Push(MakeShared<FClientSideRawData>(
					BunchData, RawDataSize, RawDataType, BunchPacketID, WireSessionId));
			}
			break;
		}

		// Note: client-side bandwidth capture used to happen here per decoded bunch. It has moved
		// into ClientDispatchReceivedData so each record can carry the resolved UObject name (resolved
		// on the game thread, not this rep thread). Replay-fed bunches never reach that path, so
		// they are naturally excluded without an explicit guard here.

		if (!BunchDataReader.IsValid()) break;
	}
	// A clean Full parse (the bunch loop completed without a desync break): the wire format is understood
	// end-to-end, so reset the incompatible-server watchdog. This is the only reset — divided-fragment
	// receives are neutral, and corrupt-marker / desync failures increment inside their branches. On a
	// healthy connection this runs on essentially every packet, so transient failures never accumulate.
	const bool bFullPacketAccepted =
		TsRepWireCompat::IsFullPacketReceiveAccepted(bParsedAnyBunch, bBunchDesync);
	if (bFullPacketAccepted && !bReplay)
	{
		ConsecutiveCorruptMarkerCount = 0;
	}
	if (!bReplay && InDividedPacketID > 0 && bFullPacketAccepted)
	{
		// Inner raw IDs and the outer divided ID are independent reliability streams. The inner
		// actions are already staged in wire order; advance/check the outer envelope last.
		DeferredCommitActions.Add([CommitPacketReceipt, InDividedPacketID]()
		{
			CommitPacketReceipt(
				InDividedPacketID, 0, 0, EServerRawDataType::DataType_None);
		});
	}
	if (bFullPacketAccepted)
	{
		ReceiptWireSessionId = WireSessionId;
		for (TFunction<void()>& CommitAction : DeferredCommitActions)
		{
			CommitAction();
		}
		if (!bReplay)
		{
			// Fresh divided bunches have no inner raw ID. Their enclosing divided ID
			// identifies delivery of all those RPCs together. Resent raw bunches retain
			// their original raw ID even inside a divided carrier, so use that first.
			const bool bFirstDividedDelivery = InDividedPacketID != 0 &&
				ClientDividedRPCReceipts.QueueOnce(WireSessionId, InDividedPacketID);
			StagedReceivedRawDataList.RemoveAll([&](const TSharedPtr<FClientSideRawData>& Payload)
			{
				if (!Payload.IsValid() || !FServerRawDataTypeHelper_IsRPC(Payload->RawDataType) ||
					!FTsRepUtils::IsReliableType(Payload->RawDataType)) return false;
				const bool bHasTransportID = Payload->PacketID != 0 || InDividedPacketID != 0;
				if (!bHasTransportID) return false; // Legacy/replay-compatible zero-ID framing.
				const bool bFirstDelivery = Payload->PacketID != 0
					? ClientRawRPCReceipts.QueueOnce(WireSessionId, Payload->PacketID) : bFirstDividedDelivery;
				Payload->bReliableTransportDuplicateChecked = bFirstDelivery;
				return !bFirstDelivery;
			});
#if UE_BUILD_DEVELOPMENT
			// Observe only fully validated, non-replay payloads that survived deduplication.
			if (ShouldTraceWorkerPath(EWorkerTracePath::PropertyReceived) && !StagedReceivedObjDataList.IsEmpty())
			{
				TraceWorkerPath(EWorkerTracePath::PropertyReceived, ClientPlayerId.Load());
			}
			if (ShouldTraceWorkerPath(EWorkerTracePath::RpcReceived) &&
				StagedReceivedRawDataList.ContainsByPredicate([](const TSharedPtr<FClientSideRawData>& Payload)
				{
					return Payload.IsValid() && FServerRawDataTypeHelper_IsRPC(Payload->RawDataType);
				}))
			{
				TraceWorkerPath(EWorkerTracePath::RpcReceived, ClientPlayerId.Load());
			}
#endif
		}
		OutReceivedObjDataList.Append(MoveTemp(StagedReceivedObjDataList));
		OutReceivedRawDataList.Append(MoveTemp(StagedReceivedRawDataList));
	}
	if (InDividedPacketID && bHasReliable && bFullPacketAccepted)
	{
		// Alert the Server to Clear Caches.
#if WITH_DEV_AUTOMATION_TESTS
		if (ClientDividedAckForTests) ClientDividedAckForTests(InDividedPacketID);
		else
#endif
		if (FTsRep::Thread()[ERepFun_Main]->ClientSendMessageLocked(
			Msg_DividedPacketIDAcked,
			FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
			InDividedPacketID) > 0)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("[Divided - Packets] FULL Packet Acked[%d] Sent to the Server."), InDividedPacketID);
		}
	}
	if (bFullPacketAccepted && !bReplay && OutAcceptedSessionGeneration)
	{
		*OutAcceptedSessionGeneration = ClientSessionGeneration.Load();
	}
	return bFullPacketAccepted;
}

void FTsRepRunnable::ClientTickReceivingMessage(bool& bClientSentSomething)
{
	bool bPollReliability = false;
	{
		FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
		bPollReliability = ClientSocket && ActiveWireSessionId.Load() != 0 && !bPlayingReplay;
	}
	if (bPollReliability)
	{
		// A lost final resend must still be retried when no new datagrams arrive.
		// Send validates the current socket/session again; no polling lock spans I/O.
		ProcessMissingBunchPacketIdCheck(0, 0, 0, EServerRawDataType::DataType_None);
	}
	// Handle Cached Divided - Packets.
	static FTsRepWriter OutCachedPacketDataWriter;
	OutCachedPacketDataWriter.Reserve(kDefaultPacketWriterCapacity);
	while (FTsRep::IsValid() && DriverTickRate.Load() > 0)
	{
		OutCachedPacketDataWriter.Reset();
		uint16 OutDividedPacketID;
		const SIZE_T CachedPacketDataSize = FTsRep::Instance().TsRepDividedPacketManager.GetValidPacket(OutCachedPacketDataWriter, OutDividedPacketID);
		if (CachedPacketDataSize == 0)
		{
			break;
		}
		UE_LOG(LogTsRepThread, Log, TEXT("[Divided - Packets] Recovering FULL Packet CachedPacketDataSize:%llu."), CachedPacketDataSize);
		ClientReceivePacketData(CachedPacketDataSize, OutCachedPacketDataWriter.GetBuffer(), ReceivedObjDataList, ReceivedRawDataList, false, false, OutDividedPacketID);
	}

	// Clear Buffers when Threads Invalid.
	if (!FTsRep::IsValid() || DriverTickRate.Load() <= 0)
	{
		ClientDestroyReceivedBuffer();
	}

	// Real Time Receiving.
	if (IsBroadcastSocketAvailable())
	{
		TsRepClientReceiveDrainPolicy::FReceiveBatchRecoveryDecision BatchRecoveryDecision;
		const bool bMapLoadInProgress = FTsRep::Cache().bClientMapLoadInProgress.Load();
		if (bMapLoadInProgress && !bReconnectWatchdogPausedForMapLoad)
		{
			bReconnectWatchdogPausedForMapLoad = true;
			FailToRequestHandshakeCount = 0;
			UE_LOG(LogTsRepThread, Log,
				TEXT("[ReconnectWatchdog] Retry budget paused while client map load is in progress."));
		}
		else if (!bMapLoadInProgress && bReconnectWatchdogPausedForMapLoad)
		{
			bReconnectWatchdogPausedForMapLoad = false;
			FailToRequestHandshakeCount = 0;
			ReconnectFailedSent = false;
			ClientTryReconnectTime = FPlatformTime::Seconds();
			UE_LOG(LogTsRepThread, Log,
				TEXT("[ReconnectWatchdog] Client map load finished; retry budget restarted."));
		}
		bool bHadPendingData = false;
		TArray<uint8> ReceivedPacketData;
		TSharedPtr<FInternetAddr> SenderAddr;
		const int32 ReceivePacketBudget =
			TsRepClientReceiveDrainPolicy::ResolvePacketBudget(
				CVarClientReceivePacketsPerTick.GetValueOnAnyThread());
		const int32 NumDatagramsDrained = TsRepClientReceiveDrainPolicy::DrainUntilEmptyOrBudget(
			ReceivePacketBudget,
			[&]() -> bool
			{
			uint32 PendingDataSize = 0;
			// Protect the nonblocking read against a concurrent game-thread
			// failure revoking this socket. Release before parsing or dispatch.
			FScopeLock ReadLock(&ClientEndpointHandshakeMutex);
			if (!ClientSocket || !ClientSocket->HasPendingData(PendingDataSize))
			{
				return false;
			}

			bHadPendingData = true;
			ReceivedPacketData.SetNumUninitialized(FMath::Min(PendingDataSize, kMaxUDPPacketSize));
			int32 BytesReceived = 0;
			if (!SenderAddr.IsValid())
			{
				SenderAddr = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM)->CreateInternetAddr();
			}
			if (!ClientSocket->RecvFrom(
					ReceivedPacketData.GetData(), ReceivedPacketData.Num(), BytesReceived, *SenderAddr))
			{
				return false;
			}
			bClientReadWakePending = false;
			ReadLock.Unlock();
			{
				uint8* ActualData = static_cast<uint8*>(ReceivedPacketData.GetData());
				int32 ActualCount = BytesReceived;
				bool bThisPacketShouldResetReconnectRetryCount = false;
				uint32 ThisPacketAcceptedSessionGeneration = 0;

				const bool bServerControlCandidate = ActualCount > 0 &&
					(*ActualData == Msg_Heartbeat || *ActualData == ServerMarker_WatermarkMismatch);
				if (ActualCount > 0 && *ActualData == ServerMarker_ObjResyncAck)
				{
					ClientReceiveObjResyncAck(ActualData, ActualCount);
				}
				else if (bServerControlCandidate)
				{
					uint8 ControlMarker = 0;
					{
						// The primary credential installer takes the same lock before revoking the active
						// session, so an old control frame cannot act across that boundary.
						FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
						const uint64 CurrentWireSessionId = ActiveWireSessionId.Load();
						if (!TsRepWireCompat::IsServerSessionControlFrameForActiveSession(
								ActualData, ActualCount, CurrentWireSessionId, ControlMarker))
						{
							FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
							UE_LOG(LogTsRepThread, Verbose,
								TEXT("Dropped malformed or stale server control frame. Marker[%u] ActiveSession[%llu]."),
								ControlMarker, CurrentWireSessionId);
						}
						else if (ControlMarker == Msg_Heartbeat)
						{
							bThisPacketShouldResetReconnectRetryCount = true;
							ThisPacketAcceptedSessionGeneration = ClientSessionGeneration.Load();
// Update client statistics.
							FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("Heartbeat"));
#if WITH_DEV_AUTOMATION_TESTS
							static const bool bAcceptanceHeartbeatEvidence = FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance"));
							if (bAcceptanceHeartbeatEvidence)
							{
								UE_LOG(LogTsRepThread, Display, TEXT("TsRep.Acceptance.Heartbeat wire=%llu generation=%llu"),
									CurrentWireSessionId, ThisPacketAcceptedSessionGeneration);
							}
#endif
						}
						else
						{
							// Retain the old watermark while reliable calls drain; a requested
							// stream restart may come from the same server. The proven Hello
							// installs the new watermark, and proof messages are exempt from
							// watermark validation. Clearing it here can strand newly queued RPCs.
							PacketIDManager.bObjResyncSuperseded = true;
							BatchRecoveryDecision.NoteWatermarkMismatch();
							ClientTryReconnectTime = 0.0;
#if !UE_BUILD_SHIPPING
							UE_LOG(LogTsRepThread, Warning,
								TEXT("[Watermark] Server reported watermark mismatch; requesting a fresh Hello proof."));
// Update client statistics.
							FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("WatermarkMismatch"));
#endif
						}
					}
				}
				else
				{
					switch (ActualCount)
					{
				case 0:
					FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
					break;
				case sizeof(uint8):
					// Protocol v2 control traffic is session-stamped. A bare byte can be stale traffic from
					// a previous server process (or unauthenticated UDP input), so it must not recover or
					// disconnect the current session.
					FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
					UE_LOG(LogTsRepThread, Verbose,
						TEXT("Dropped sessionless one-byte server control frame. Marker[%u]."),
						*ActualData);
					break;
				case sizeof(uint16):
					// Legacy secondary-addressed Hello carried no primary-delivered proof.
					FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
					break;
#if 0
					// Hello from server received
					{
						const uint16 ReceivedCode = *static_cast<uint16*>(static_cast<void*>(ActualData));
						ClientDestroyReceivedBuffer();
						ClientListenPort = ReceivedCode;
						if (ClientResponseHelloToServer(ReceivedCode, FGuid()))
						{
							bClientSentSomething = true;
						}
						// A Hello may be a re-handshake after a watermark mismatch. It intentionally does
						// not re-arm the shared IncompatibleServer gate; only Main runnable initialization does.
// Update client statistics.
						FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("Hello"));
						++ClientProfileInfo.RequestHandshakeCount;
					}
					break;
#endif
				default:
					// Normal received data
					{
						const bool bAccepted = ClientReceivePacketData(
							ActualCount, ActualData, ReceivedObjDataList, ReceivedRawDataList,
							false, false, 0, &ThisPacketAcceptedSessionGeneration);
						bThisPacketShouldResetReconnectRetryCount = bAccepted;
						if (!bAccepted)
						{
							break;
						}
							// A recovered receive is committed only in the generation-checked block below;
							// it intentionally does not re-arm the shared IncompatibleServer gate.
// Update client statistics.
						FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("Bunches"));
					}
					break;
				}
				}
				if (bThisPacketShouldResetReconnectRetryCount)
				{
					// Preserve a successful receive even if a later datagram in this same drain is
					// stale or malformed. The generation is revalidated once after the bounded batch.
					BatchRecoveryDecision.NoteAcceptedReceive(ThisPacketAcceptedSessionGeneration);
				}
// Update client statistics.
				FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.ClientReceivedBytes += ActualCount;
				FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.ClientReceivedTimeSecond = FPlatformTime::Seconds();
			}
			return true;
			});

		// A cap hit is not a packet drop: remaining datagrams stay in the kernel queue for the next
		// tick. Count only a true backlog, not a drain that happened to end exactly at the cap.
		if (NumDatagramsDrained >= ReceivePacketBudget)
		{
			FScopeLock ReadLock(&ClientEndpointHandshakeMutex);
			uint32 RemainingDataSize = 0;
			if (ClientSocket && ClientSocket->HasPendingData(RemainingDataSize))
			{
				// Retain the existing yield after a full drain budget.
				bClientReadWakePending = true;
				INC_DWORD_STAT(STAT_TsRepThread_ClientReceiveDrainCapHits);
				UE_LOG(LogTsRepThread, Verbose,
					TEXT("[Reliability][Client] UDP receive drain hit its per-tick cap (%d); data remains queued (next datagram %u bytes)."),
					ReceivePacketBudget, RemainingDataSize);
			}
		}

		if (BatchRecoveryDecision.bShouldCommitRecovery)
		{
			FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
			if (!TsRepWireCompat::CanCommitReceiveRecovery(
					BatchRecoveryDecision.AcceptedSessionGeneration,
					ClientSessionGeneration.Load(),
					ActiveWireSessionId.Load()))
			{
				UE_LOG(LogTsRepThread, VeryVerbose,
					TEXT("Ignored receive recovery from revoked session generation[%u]; current generation[%u]."),
					BatchRecoveryDecision.AcceptedSessionGeneration, ClientSessionGeneration.Load());
			}
			else
			{
				if (ClientEndpointHandshakeState.ConfirmProof(
						ActiveWireSessionId.Load(),
						ClientEndpointHandshakeState.GetSocketGeneration()))
				{
					UE_LOG(LogTsRepThread, Log,
						TEXT("[Handshake - Client] Endpoint proof confirmed by downstream session [%llu]."),
						ActiveWireSessionId.Load());
				}
				// 必须收到当前会话的有效下行包；仅发出 proof 不能视为握手成功。
				bEverHandshakedThisPrimarySession = true;
				// A validated heartbeat or gameplay packet is sufficient proof of recovery.
				if (ReconnectFailedSent)
				{
					FTsRepCache& Cache = FTsRep::Cache();
					const uint32 FailureGeneration = Cache.ClientReconnectStateGeneration.Load();
					const uint32 RecoveryGeneration =
						Cache.ClientReconnectStateGeneration.IncrementExchange() + 1;
					const TWeakObjectPtr<UGameNetConnection> ExpectedConnection = ClientPrimaryConnection;
					const uint64 ExpectedPrimaryToken = ClientPrimarySessionToken;
					AsyncTask(ENamedThreads::GameThread,
						[FailureGeneration, RecoveryGeneration, ExpectedConnection, ExpectedPrimaryToken]()
						{
							if (!FTsRep::IsValid()) return;
							UGameNetConnection* Connection = ExpectedConnection.Get();
							if (!Connection) return;
							FTsRepCache& CurrentCache = FTsRep::Cache();
							if (!TsRepClientStartupPolicy::CanDeliverReconnectRecovery(
									RecoveryGeneration, CurrentCache.ClientReconnectStateGeneration.Load(),
									FailureGeneration, CurrentCache.ClientReconnectFailureDeliveredGeneration.Load(),
									ExpectedPrimaryToken, Connection->TsRepPrimarySessionToken,
									Connection->GetConnectionState() == USOCK_Closed)) return;
							// Recovery is informational. Never trigger the disconnect fallback on a healthy session.
							FTsRepUtils::ExecToGameInstance(TEXT("ConnectionRecovered"));
						});
					ReconnectFailedSent = false;
					ConsecutiveCorruptMarkerCount = 0;
					bCorruptMarkerKickSent = false;
				}
				ClientTryReconnectTime = FPlatformTime::Seconds();
				FailToRequestHandshakeCount = 0;
			}
		}
		// Commit any validated downstream confirmation before the bounded proof
		// retry/terminal decision, including when both land in this receive drain.
		ClientHandleReconnectWatchdog(bHadPendingData, bClientSentSomething);
	}
}

void FTsRepRunnable::ClientHandleReconnectWatchdog(bool bHadPendingData, bool& bClientSentSomething)
{
	// Hold primary ownership stable through the failure decision and any port
	// request. BeginClientPrimarySession cannot publish a successor mid-tick.
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	{
		if (!TsRepClientStartupPolicy::CanUsePrimaryEndpoint(
				ClientSocketPrimarySessionToken, ClientPrimarySessionToken, bIncompatibleKickCommitted) ||
			ServerEndpointPrimarySessionToken != ClientPrimarySessionToken)
		{
			// BeginClientPrimarySession can publish a successor before its typed socket
			// init reaches this worker. The old socket and receipts belong to the
			// predecessor; they must not spend the successor's watchdog budget.
			FailToRequestHandshakeCount = 0;
			ClientTryReconnectTime = FPlatformTime::Seconds();
			if (ReconnectFailedSent)
			{
				FTsRepCache& Cache = FTsRep::Cache();
				if (Cache.ClientReconnectFailureDeliveredGeneration.Load() !=
					Cache.ClientReconnectStateGeneration.Load())
				{
					Cache.ClientReconnectStateGeneration.IncrementExchange();
					ReconnectFailedSent = false;
				}
			}
			return;
		}
	}
	// A fresh proof changes the receiver receipt namespace. Keep the proven wire,
	// its queued receive state and watchdog budget while outstanding reliable RPCs
	// use their bounded retry window.
	if (!ClientTickUnconfirmedProof(FPlatformTime::Seconds(), bClientSentSomething))
	{
		return;
	}
	// Until the server's matching downstream frame arrives, sending the proof is
	// tentative. A generic reconnect would revoke the exact nonce needed to retry it.
	if (ClientEndpointHandshakeState.HasUnconfirmedProof())
	{
		return;
	}
	const bool bDeferredForReliableRPCs = ClientDeferReconnectForPendingReliableRPCs();
#if WITH_DEV_AUTOMATION_TESTS
	if (bDeferredForReliableRPCs && !bHadPendingData && ClientSocket &&
		FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptancePendingReliableAckLoss")) &&
		FPlatformTime::Seconds() - ClientTryReconnectTime >
			FTsRep::Cache().GetTimeoutSecondsByLocalPing(
				TsRepClientReceiveDrainPolicy::ResolveReconnectInactivitySeconds(
					GTryToReconnectTimeDelta, ActiveWireSessionId.Load() != 0)))
	{
		FString ArmedFile;
		FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceAckLossArmedFile="), ArmedFile);
		static uint64 LoggedDeferredWire = 0;
		const uint64 Wire = ActiveWireSessionId.Load();
		if (Wire != 0 && LoggedDeferredWire != Wire && !ArmedFile.IsEmpty() &&
			IFileManager::Get().FileExists(*ArmedFile))
		{
			LoggedDeferredWire = Wire;
			UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.ReliableWatchdogDeferred player=%llu wire=%llu primary=%llu pending=%d"),
				ClientPlayerId.Load(), Wire, ClientPrimarySessionToken,
				FTsRep::Cache().ReliableRPCs.NumPending());
		}
	}
#endif
	if (!bHadPendingData && !bDeferredForReliableRPCs && !bReconnectWatchdogPausedForMapLoad && !ReconnectFailedSent &&
		FailToRequestHandshakeCount > (bEverHandshakedThisPrimarySession ? GClientReconnectTryMax :
			FMath::Max(1, CVarClientInitialHandshakeTryMax.GetValueOnAnyThread())))
	{
// Reset client state.
		FailToRequestHandshakeCount = 0;
		ReconnectFailedSent = true;
		const uint32 FailureGeneration =
			FTsRep::Cache().ClientReconnectStateGeneration.IncrementExchange() + 1;
		const bool bRouterUnreachable = !bEverHandshakedThisPrimarySession;
		const uint16 RouterPortForFailure = ClientRouterPort ? ClientRouterPort : TS_REP_ROUTER_PORT;
		// Revalidate on the game thread: LoadMap can delay this callback long enough for the
		// connection to recover or for a new world to replace the failed connection.
		AsyncTask(ENamedThreads::GameThread, [FailureGeneration, bRouterUnreachable, RouterPortForFailure]()
		{
			if (!FTsRep::IsValid())
			{
				return;
			}
			FTsRepCache& Cache = FTsRep::Cache();
			if (Cache.bClientMapLoadInProgress.Load() ||
				Cache.ClientReconnectStateGeneration.Load() != FailureGeneration)
			{
				UE_LOG(LogTsRepThread, Log,
					TEXT("[ReconnectWatchdog] Suppressed stale reconnect failure (generation %u)."),
					FailureGeneration);
				return;
			}
			Cache.ClientReconnectFailureDeliveredGeneration = FailureGeneration;
			FTsRepUtils::ExecToGameInstance(TsRepClientReconnectFailure::BuildCommand(
				bRouterUnreachable, RouterPortForFailure));
		});
	}
	else if (!bHadPendingData && !bDeferredForReliableRPCs && ClientSocket &&
		(FPlatformTime::Seconds() - ClientTryReconnectTime > FTsRep::Cache().GetTimeoutSecondsByLocalPing(
			TsRepClientReceiveDrainPolicy::ResolveReconnectInactivitySeconds(
				GTryToReconnectTimeDelta, ActiveWireSessionId.Load() != 0))))
	{
		ClientTryReconnectTime = FPlatformTime::Seconds(); // Try again later

		// Mark as Failed to Handshake first, will reset when Message Received.
		if (!bReconnectWatchdogPausedForMapLoad)
		{
			if (!ReconnectFailedSent)
				TsRepIPv6Diagnostics::RecordHeartbeatRecovery(ServerEndpoint, ActiveWireSessionId.Load(), FailToRequestHandshakeCount);
			++FailToRequestHandshakeCount;
		}

		if (uint16 ValidPort = ClientGenerateValidPort();
			ValidPort != ClientListenPort || ClientListenPort == 0)
		{
			if (ClientRequestHelloFromServer(ValidPort) > 0)
			{
				bClientSentSomething = true;
			}
			++ClientProfileInfo.RequestHandshakeCount;
		}
	}
}

void FTsRepRunnable::ClientTickCommonPendingData()
{
	while (const auto* PendingData = PendingCommonPendingDataList.Pop())
	{
		FTsRepReader TsRepReader(PendingData->GetData(), PendingData->DataSize, false);
		switch (PendingData->Type)
		{
		case C_PrintObjTsRepArchives:
		{
			UE_LOG(LogTsRepThread, Log, TEXT("Client Tick Print Obj TsRep Archives."));
			PLAYER_UNIQUE_TYPE FromPlayerUniqueId;
			TsRepReader << FromPlayerUniqueId;
			FString DestinationFolder;
			TsRepReader << DestinationFolder;
			FTsRep::Task().AddDelayTask([DestinationFolder]()
				{
					TRACE_CPUPROFILER_EVENT_SCOPE(AddDelayTask002);
					FString Str;
					Str += TEXT("=============================================================================\n");
					Str += FString::Printf(TEXT("Thread: %d - PrintObjTsRepArchives (CLIENT)\n"), FPlatformTLS::GetCurrentThreadId());
					Str += TEXT("=============================================================================\n\n");

					// Group objects by their UClass
					TMap<FString, TArray<TTuple<UObject*, FTsRepArchive*>>> ClassifiedObjects;
					UGameNetDriver* NetDriver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver);

					for (FTsRepObjectIterator It; It; ++It)
					{
						ITsRepExecObject* Interface = Cast<ITsRepExecObject>(*It);
						if (UObject* Object = Cast<UObject>(Interface))
						{
							if (Interface && Interface->GetTsRepArchive())
							{
								FString ClassName = Object->GetClass()->GetName();
								ClassifiedObjects.FindOrAdd(ClassName).Add(MakeTuple(Object, Interface->GetTsRepArchive()));
							}
						}
					}

					// Sort class names
					TArray<FString> ClassNames;
					ClassifiedObjects.GetKeys(ClassNames);
					ClassNames.Sort();

					int32 TotalObjects = 0;
					for (const auto& Item : ClassifiedObjects)
					{
						TotalObjects += Item.Value.Num();
					}

					Str += TEXT("┌─────────────────────────────────────────────────────────────────────────────┐\n");
					Str += FString::Printf(TEXT("│ OBJECT SPECIFIC ARCHIVES (Total: %d, Classes: %d)\n"), TotalObjects, ClassNames.Num());
					Str += TEXT("└─────────────────────────────────────────────────────────────────────────────┘\n\n");

					// Build output for each class
					for (const FString& ClassName : ClassNames)
					{
						const TArray<TTuple<UObject*, FTsRepArchive*>>& Objects = ClassifiedObjects[ClassName];

						Str += TEXT("┌─────────────────────────────────────────────────────────────────────────────┐\n");
						Str += FString::Printf(TEXT("│ CLASS: %s (Count: %d)\n"), *ClassName, Objects.Num());
						Str += TEXT("└─────────────────────────────────────────────────────────────────────────────┘\n\n");

						int32 Count = 0;
						for (const auto& ObjectTuple : Objects)
						{
							UObject* Object = ObjectTuple.Get<0>();
							FTsRepArchive* Archive = ObjectTuple.Get<1>();

							FNetworkGUID ObjNetGUID = (NetDriver && NetDriver->GuidCache.IsValid()) ? NetDriver->GuidCache->GetNetGUID(Object) : FNetworkGUID();
							FString ArchiveHash = Archive->CalculatePropertiesHash();
							FString PropertiesStr = Archive->ToString();
							int32 PropertiesCount = Archive->GetPropertiesCount();
							bool bIsValid = Archive->IsValid();

							Str += FString::Printf(TEXT("[%d] "), ++Count);
							Str += TEXT("─────────────────────────────────────────────────────────────────────────\n");
							Str += FString::Printf(TEXT("  Object Name       : %s\n"), *Object->GetName());
							Str += FString::Printf(TEXT("  IsValid           : %s\n"), bIsValid ? TEXT("✓ true") : TEXT("✗ false"));
							Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
							Str += FString::Printf(TEXT("  UniqueID          : %lu\n"), FTsRepUtils::GetUniqueID(Object));
							Str += FString::Printf(TEXT("  ClassIndex        : %d\n"), FTsRep::Cache().GetClassIndex(FTsRepUtils::GetUniqueID(Object)));
							Str += FString::Printf(TEXT("  NetGUID           : %llu\n"), ObjNetGUID.ObjectId);
							Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
							Str += FString::Printf(TEXT("  ArchiveHash       : %s\n"), ArchiveHash.IsEmpty() ? TEXT("<empty>") : *ArchiveHash);
							Str += FString::Printf(TEXT("  PropertiesCount   : %d\n"), PropertiesCount);

							if (PropertiesCount > 0 && !PropertiesStr.IsEmpty() && !PropertiesStr.Contains(TEXT("PropertiesMap(0)")))
							{
								// Clean up property formatting
								PropertiesStr.TrimStartAndEndInline();
								PropertiesStr = PropertiesStr.Replace(TEXT(",\n"), TEXT("\n"));
								PropertiesStr = PropertiesStr.Replace(TEXT("\n\n"), TEXT("\n"));
								PropertiesStr = PropertiesStr.Replace(TEXT("\n"), TEXT("\n      "));

								Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
								Str += TEXT("  Properties        :\n");
								Str += FString::Printf(TEXT("      %s\n"), *PropertiesStr);
							}
							else
							{
								Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
								Str += TEXT("  Properties        : <empty>\n");
							}

							// RPC Functions of the corresponding Object (indexed to match the wire MsgId).
							Str += TEXT("  ─────────────────────────────────────────────────────────────────────\n");
							FString RPCFuncStr = FTsRepRPCArchive::ObjNetFunctionListToString(Object->GetClass());
							if (RPCFuncStr.IsEmpty())
							{
								Str += TEXT("  RPC Functions     : <none declared>\n");
							}
							else
							{
								Str += TEXT("  RPC Functions     :");
								Str += RPCFuncStr;
								Str += TEXT("\n");
							}
							Str += TEXT("\n");
						}
					}

					if (TotalObjects == 0)
					{
						Str += TEXT("  < No Client Object Archives >\n\n");
					}

					Str += TEXT("=============================================================================\n");
					FTsRepUtils::SaveToFile(FString::Printf(TEXT("PrintObjTsRepArchives_Client")), Str, DestinationFolder);
				}
#if !UE_BUILD_SHIPPING
				, FString::Printf(TEXT("PrintObjTsRepArchives Client"))
#endif
			);
			break;
		}
		case C_ClientPendingPrivateAddNetTypes:
		{
			FString Key;
			TsRepReader << Key;
			uint8 TypeUint8;
			TsRepReader << TypeUint8;
			ETsRepReliableType ReliableType;
			TsRepReader << ReliableType;
			// Private Variables Replication.
			FTsRep::Instance().SharedPrivateRepArchive()->AddNetType(Key, static_cast<ETsNetSerializationParamType>(TypeUint8), ReliableType);
			break;
		}
		case C_ClientClearPrivateArchiveCaches:
		{
			FTsRep::Instance().SharedPrivateRepArchive()->ClearPropertyMapMemory();
			break;
		}
		case C_ClientPendingGlobalAddNetTypes:
		{
			FString Key;
			TsRepReader << Key;
			uint8 TypeUint8;
			TsRepReader << TypeUint8;
			ETsRepReliableType ReliableType;
			TsRepReader << ReliableType;
			// Private Variables Replication.
			FTsRep::Instance().GlobalRepArchive()->AddNetType(Key, static_cast<ETsNetSerializationParamType>(TypeUint8), ReliableType);
			break;
		}
		case C_ClientTryToRecoverGlobalArchiveCaches:
		{
			TArray<FTsRepPropertySimpleInfo> OutPropertiesSimpleMap;
			TsRepReader << OutPropertiesSimpleMap;
			for (auto& Info : OutPropertiesSimpleMap)
			{
				FTsRep::Instance().GlobalRepArchive()->AddNetType(Info.Key, Info.Type, Info.ReliableType);
			}
			break;
		}
		}
		delete PendingData;
	}
}

void FTsRepRunnable::ClientDispatchReceivedData()
{
	if (!FTsRep::IsValid() || DriverTickRate.Load() <= 0) return;

	// A game-thread send failure may revoke the endpoint and clear the
	// receiving lists. Take ownership of one batch before building GT tasks.
	FScopeLock BatchLock(&ClientEndpointHandshakeMutex);
	if (ReceivedObjDataList.IsEmpty() && ReceivedRawDataList.IsEmpty() && NetLagClientObjDeferredQueue.IsEmpty()) return;

	const float NetLagMs = DebugExecMap.Contains(EServerExecCmdType::Exec_NetLag)
		? DebugExecMap[EServerExecCmdType::Exec_NetLag].NumberValue : 0.0f;
	// Debugs End.

	// NetLag: move all fresh arrivals into the deferred queue with a per-packet release time,
	// then promote entries that are now due back into ReceivedObjDataList for processing below.
	if (NetLagMs > 0.0f)
	{
		const double Now = FPlatformTime::Seconds();
		const double ReleaseDelta = NetLagMs / 1000.0;
		for (TSharedPtr<FClientSideObjData>& Item : ReceivedObjDataList)
		{
			NetLagClientObjDeferredQueue.Emplace(Now + ReleaseDelta, MoveTemp(Item));
		}
		ReceivedObjDataList.Empty();
		ensureMsgf(NetLagClientObjDeferredQueue.Num() < 2000,
			TEXT("Client NetLag deferred queue exceeded 2000 entries — consider reducing NetLag value."));
		// Release packets whose delay has expired.
		for (int32 i = 0; i < NetLagClientObjDeferredQueue.Num(); )
		{
			if (Now >= NetLagClientObjDeferredQueue[i].Key)
			{
				ReceivedObjDataList.Add(MoveTemp(NetLagClientObjDeferredQueue[i].Value));
				NetLagClientObjDeferredQueue.RemoveAt(i, 1, EAllowShrinking::No);
			}
			else
			{
				++i;
			}
		}
	}
	else if (NetLagClientObjDeferredQueue.Num() > 0)
	{
		// Lag was just disabled — flush everything immediately.
		for (TPair<double, TSharedPtr<FClientSideObjData>>& Pair : NetLagClientObjDeferredQueue)
		{
			ReceivedObjDataList.Add(MoveTemp(Pair.Value));
		}
		NetLagClientObjDeferredQueue.Empty();
	}

	auto Objects = MoveTemp(ReceivedObjDataList);
	auto RawRecords = MoveTemp(ReceivedRawDataList);
	const uint32 ExpectedClientSessionGeneration = ClientSessionGeneration.Load();
	const uint64 BatchSession = ActiveWireSessionId.Load();
	const bool bPayloadIsReplay = bPlayingReplay;
	BatchLock.Unlock();

	// Preserve property-before-RPC task order. Walk forward once, avoiding
	// an array shift for every property ahead of a queued RPC.
	for (const auto& Item : Objects)
	{
		FClientSideObjData* TmpReceivedData = Item.Get();
		check(TmpReceivedData)
		const uint64 ExpectedWireSessionId = TmpReceivedData->WireSessionId;
		if (!TsRepWireCompat::IsBufferedPayloadSessionAccepted(bPayloadIsReplay, ExpectedWireSessionId, BatchSession))
		{
			continue;
		}
		const auto RawData = TmpReceivedData->Data;
		auto RawDataSize = TmpReceivedData->DataSize;
		auto FromDSPort = TmpReceivedData->FromDSPort;
		auto ActorGUID = TmpReceivedData->ActorGUID;
		auto PacketID = TmpReceivedData->PacketID;
		auto DebugInfo = MoveTemp(TmpReceivedData->DebugInfo);
		const EServerRawDataType RawDataType = TmpReceivedData->RawDataType;
		if (GIsObjSpecifyBufferDebugEnabled && PacketID > 0)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("%s Handling Obj Specific Data of PacketId[%d].%s"),
				ANSI_TO_TCHAR(__FUNCTION__),
				PacketID,
				*DebugInfo);
		}
		if (EnsureMsgf(RawDataSize > 0, TEXT("RawDataSize[%d]"), RawDataSize))
		{
			TArray<uint8> InBuffer;
			InBuffer.Append(static_cast<uint8*>(RawData), RawDataSize);
			// TEST-ONLY (Exec_CorruptObjData): fill the payload with 0xFF while keeping its size, so
			// DeserializeChangedBitListCompact reads mode bit = 1 (sparse) followed by an all-ones
			// count or property index that overruns this archive's layout. That is a genuine decode
			// failure (ETsRepApplyOutcome::DecodeFailed), which is what drives the resend request.
			//
			// This used to zero the buffer. That produced a *well-formed* payload whose change mask
			// simply selected nothing - and an empty delta is now consumed as a successful no-op, so
			// zeroing would quietly stop testing anything. It was also byte-identical to what the
			// server legitimately emitted when every property was filtered out for a player, which is
			// how an ordinary empty delta came to be reported as a corrupt packet in the first place.
			// Decrements the armed count so exactly N payloads are corrupted.
			if (FServerExecCmdData* CorruptCmd = DebugExecMap.Find(EServerExecCmdType::Exec_CorruptObjData);
				CorruptCmd && CorruptCmd->NumberValue >= 1.0)
			{
				FMemory::Memset(InBuffer.GetData(), 0xFF, InBuffer.Num());
				CorruptCmd->NumberValue -= 1.0;
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[Exec_CorruptObjData] Corrupted obj-specific payload (filled %d bytes with 0xFF). PacketID[%d], ActorGUID[%llu], Remaining[%d]."),
					InBuffer.Num(), PacketID, ActorGUID.ObjectId, static_cast<int32>(CorruptCmd->NumberValue));
			}
			FTsRep::Task().AddDelayTask([PacketID, InBuffer = MoveTemp(InBuffer), FromDSPort, ActorGUID, DebugInfo = MoveTemp(DebugInfo), RawDataType, ExpectedClientSessionGeneration, ExpectedWireSessionId, bPayloadIsReplay]()
			{
				TRACE_CPUPROFILER_EVENT_SCOPE(AddDelayTask003);
				FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
				if (!MainRunnable || !MainRunnable->IsDeferredClientPayloadSessionCurrent(
						bPayloadIsReplay, ExpectedClientSessionGeneration, ExpectedWireSessionId))
				{
					return;
				}
				// ResolvedObjName is filled by ClientExecReceivedObjSpecificData on the game thread
				// (UObject resolution is not safe on the rep thread). Empty when the object could not
				// be resolved (NetGUIDNotCached / NetDriverInvalid / beyond relevancy).
				FString ResolvedObjName;
				FTsRep::Instance().ClientExecReceivedObjSpecificData(
					RawDataType, PacketID, InBuffer, InBuffer.Num(), FromDSPort, ActorGUID, 0,
					DebugInfo, ExpectedClientSessionGeneration, bPayloadIsReplay, &ResolvedObjName, ExpectedWireSessionId);
			}
#if !UE_BUILD_SHIPPING
#if STATS
			, FThreadStats::IsCollectingData() ? FString::Printf(TEXT("ClientExecReceivedObjSpecificData ObjGUID:%u"), ActorGUID.ObjectId) : FString()
#else
			, FString()
#endif
#endif
// GFrameCounter does not advance during MoviePlayer, so this game-thread handoff must use zero-frame delay.
			, 0
			);
		}
	}
	Objects.Reset();
	int32 DeferredCount = 0;
	for (int32 Index = 0; Index < RawRecords.Num(); ++Index)
	{
		FClientSideRawData* ReceivedRawData = RawRecords[Index].Get();
		if (!ReceivedRawData)
		{
			continue;
		}
		const uint64 ExpectedWireSessionId = ReceivedRawData->WireSessionId;
		if (!TsRepWireCompat::IsBufferedPayloadSessionAccepted(bPayloadIsReplay, ExpectedWireSessionId, BatchSession))
		{
			continue;
		}
		auto RawDataSize = ReceivedRawData->DataSize;
		EServerRawDataType RawDataType = ReceivedRawData->RawDataType;
		const uint16 PacketID = ReceivedRawData->PacketID;
		const bool bSharedArchiveReady = FTsRep::Instance().SharedPrivateRepArchive()->IsValid();
		const bool bGlobalArchiveReady = FTsRep::Instance().GlobalRepArchive()->IsValid();
		if (((RawDataType == EServerRawDataType::DataType_PlayerSpecify || RawDataType == EServerRawDataType::DataType_PlayerSpecify_Reliable) &&
			!bSharedArchiveReady) ||
			(RawDataType == EServerRawDataType::DataType_Global &&
			!bGlobalArchiveReady))
		{
			// Not Ready To received Global Scope Data.
			// Wait to next round.
			if (Index != DeferredCount) RawRecords[DeferredCount] = MoveTemp(RawRecords[Index]);
			++DeferredCount;
			UE_LOG(LogTsRepThread, Warning, TEXT("Skipping %s raw data (%d bytes) while waiting for archives. SharedReady=%s GlobalReady=%s"),
				*UEnum::GetValueAsString(RawDataType),
				RawDataSize,
				bSharedArchiveReady ? TEXT("true") : TEXT("false"),
				bGlobalArchiveReady ? TEXT("true") : TEXT("false"));
			continue;
		}

		// Client-side bandwidth capture for non-RPC raw-data types (Global / PlayerSpecify). These
		// carry no UObject identity, so ObjName/FromDSPort/NetGUID are left empty — only the type,
		// payload size, and PacketID are recorded. Ownership is classified from the type alone:
		// PlayerSpecify is per-player private data addressed to this client (Self), Global stays n/a.
		// RPC records are NOT captured here: their target object GUID is only available after RPC
		// serialization in the game-thread dispatch below, so they are recorded there with the resolved
		// object name. Captured here (rep thread) once the archive-ready gate passes; Add is
		// mutex-protected so it is safe alongside the game-thread Adds.
		if (GClientBandwidthProfileEnabled && !FServerRawDataTypeHelper_IsRPC(RawDataType))
		{
			ClientBandwidthProfileData.Add(RawDataType, static_cast<uint32>(RawDataSize),
				0, 0, PacketID, FTsRepUtils::GetClientRecordOwnerType(RawDataType), FString(), FString());
		}

		// Debugs:
		bool bNeedToAcked = true;
		if (DebugExecMap.Contains(EServerExecCmdType::Exec_NoRPCAck) &&
			DebugExecMap[EServerExecCmdType::Exec_NoRPCAck].BoolValue)
		{
			bNeedToAcked = false;
		}
		// Debugs End.

		const bool bReliableTransportDuplicateChecked = !bPayloadIsReplay && ReceivedRawData->bReliableTransportDuplicateChecked;
		FTsRep::Task().AddDelayTask([this, RawDataType, RawDataSize, Payload = MoveTemp(RawRecords[Index]), bNeedToAcked, bSharedArchiveReady, bGlobalArchiveReady, PacketID, ExpectedClientSessionGeneration, ExpectedWireSessionId, bPayloadIsReplay, bReliableTransportDuplicateChecked]()
		{
			TRACE_CPUPROFILER_EVENT_SCOPE(AddDelayTask004);
			FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
			if (!MainRunnable || MainRunnable != this ||
				!MainRunnable->IsDeferredClientPayloadSessionCurrent(
					bPayloadIsReplay, ExpectedClientSessionGeneration, ExpectedWireSessionId))
			{
				return;
			}
			if (FTsRep::Thread()[ERepFun_Main]->IsRunning())
			{
				auto ApplyPropertyPayload = [&](FTsRepArchive* Archive, const TCHAR* ScopeName,
					TAtomic<uint32>& ConsecutiveFailureCount)
				{
					TsRepWireCompat::FSchemaEnvelopeView SchemaView;
					const TsRepWireCompat::ESchemaEnvelopeResult SchemaResult =
						Archive
							? TsRepWireCompat::ValidateSchemaEnvelope(
								*Archive, static_cast<uint8*>(Payload->Data), RawDataSize, SchemaView)
							: TsRepWireCompat::ESchemaEnvelopeResult::Malformed;
					if (SchemaResult != TsRepWireCompat::ESchemaEnvelopeResult::Valid)
					{
						const bool bSchemaFinalizedForFailure = Archive &&
							TsRepWireCompat::IsLocalSchemaFinalizedForEnvelopeFailure(
								*Archive, SchemaView);
						uint32 FailureCount = 0;
						{
							FScopeLock SessionLock(&ClientEndpointHandshakeMutex);
							if (!TsRepWireCompat::IsDeferredClientPayloadSessionAccepted(
									bPayloadIsReplay, ExpectedClientSessionGeneration,
									ClientSessionGeneration.Load(), ExpectedWireSessionId,
									ActiveWireSessionId.Load()))
							{
								return false;
							}
							FailureCount = bSchemaFinalizedForFailure
								? ConsecutiveFailureCount.IncrementExchange() + 1
								: 0;
						}
						const bool bEscalate = TsRepWireCompat::ShouldEscalateSchemaEnvelopeFailure(
							SchemaResult, bSchemaFinalizedForFailure, FailureCount);
						if (bEscalate)
						{
							UE_LOG(LogTsRepThread, Error,
								TEXT("Rejected %s payload after %u consecutive invalid schema envelopes. PacketID[%u] Remote[Version=%u Count=%u Fingerprint=0x%016llX] Local[Count=%d Fingerprint=0x%016llX]."),
								ScopeName, FailureCount, PacketID, SchemaView.FormatVersion,
								SchemaView.PropertyCount, SchemaView.Fingerprint,
								Archive ? Archive->GetPropertiesCount() : 0,
								Archive ? Archive->GetWireSchemaFingerprint() : 0);
							FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
							if (!bPayloadIsReplay && MainRunnable && MainRunnable == this &&
								!MainRunnable->bPlayingReplay &&
								MainRunnable->TryCommitIncompatibleServerKick(
									ExpectedClientSessionGeneration))
							{
								// The canonical gate releases the endpoint mutex before archive/gameplay teardown.
								FTsRepUtils::ExecToGameInstance(
									TEXT("ClientReturnToMainMenu IncompatibleServer"));
							}
						}
						else
						{
							UE_LOG(LogTsRepThread, Warning,
								TEXT("Dropped %s payload before decode: schema envelope %s. PacketID[%u] FailureCount[%u/%u] LocalSchemaFinalized[%s]."),
								ScopeName,
								SchemaResult == TsRepWireCompat::ESchemaEnvelopeResult::Mismatch
									? TEXT("does not match") : TEXT("is malformed"),
								PacketID, FailureCount,
								TsRepWireCompat::SchemaEnvelopeFailureKickCount,
								bSchemaFinalizedForFailure ? TEXT("true") : TEXT("false"));
						}
						return false;
					}
					{
						FScopeLock SessionLock(&ClientEndpointHandshakeMutex);
						if (!TsRepWireCompat::IsDeferredClientPayloadSessionAccepted(
								bPayloadIsReplay, ExpectedClientSessionGeneration,
								ClientSessionGeneration.Load(), ExpectedWireSessionId,
								ActiveWireSessionId.Load()))
						{
							return false;
						}
						ConsecutiveFailureCount.Store(0);
					}
					return Archive->SerializeFromRawData(
						const_cast<uint8*>(SchemaView.Payload),
						static_cast<uint32>(SchemaView.PayloadBytes));
				};

				// Use Game Thread TsRepArchive.
				switch (RawDataType)
				{
				case EServerRawDataType::DataType_Global:
				{
					if (bGlobalArchiveReady)
					{
						ApplyPropertyPayload(
							FTsRep::Instance().GlobalRepArchive(), TEXT("Global"),
							ConsecutiveGlobalSchemaEnvelopeFailureCount);
					}
				}
				break;
				case EServerRawDataType::DataType_PlayerSpecify:
				case EServerRawDataType::DataType_PlayerSpecify_Reliable:
				{
					if (bSharedArchiveReady)
					{
						ApplyPropertyPayload(
							FTsRep::Instance().SharedPrivateRepArchive(), TEXT("PlayerSpecify"),
							ConsecutivePlayerSchemaEnvelopeFailureCount);
					}
				}
				break;
				default:
					if (FServerRawDataTypeHelper_IsRPC(RawDataType))
					{
						FNetworkGUID OutObjGUID;
						TRACE_CPUPROFILER_EVENT_SCOPE(SerializeToObject);
						FString RPCDebugInfo;
						FTsRepRPCArchive::SerializeToObject(static_cast<uint8*>(Payload->Data), RawDataSize, RawDataType, OutObjGUID, RPCDebugInfo, GClientBandwidthProfileEnabled, bReliableTransportDuplicateChecked);
						if (!MainRunnable->IsDeferredClientPayloadSessionCurrent(
								bPayloadIsReplay, ExpectedClientSessionGeneration, ExpectedWireSessionId))
						{
							break;
						}
						// Client-side bandwidth capture for RPC: the target object GUID is extracted
						// from the RPC serialization (OutObjGUID). Resolve the UObject name on the
						// game thread via the same NetDriver lookup SerializeToObject uses, so the
						// record shows which actor/component the RPC targeted. For game-instance RPCs
						// OutObjGUID is invalid and the record carries only type/size/PacketID.
						// The RPC debug summary (function name, payload bytes, resolution status) is
						// captured into RPCDebugInfo and stored on the record's DebugStr.
						// Recorded regardless of execution success. Add is mutex-protected.
						if (GClientBandwidthProfileEnabled)
						{
							FString ResolvedObjName;
							// Seed ownership from the type: non-object-bound client RPC (RPC_Client) is
							// addressed to this player, so it is Self. Object-bound RPCs start n/a and are
							// refined below once their target actor resolves.
							uint8 OwnerType = FTsRepUtils::GetClientRecordOwnerType(RawDataType);
							if (OutObjGUID.IsValid())
							{
								if (UObject* Obj = FTsRep::Thread()[ERepFun_Main]->GetObjectFromNetGUID(OutObjGUID); Obj && ::IsValid(Obj))
								{
									ResolvedObjName = Obj->GetName();
									// Delay task runs on the game thread, so ownership walking is safe here.
									OwnerType = FTsRepUtils::GetClientRecordOwnerType(Obj);
								}
							}
							FTsRep::Thread()[ERepFun_Main]->ClientBandwidthProfileData.Add(
								RawDataType, static_cast<uint32>(RawDataSize), 0,
								OutObjGUID.IsValid() ? OutObjGUID.ObjectId : 0, PacketID, OwnerType, ResolvedObjName, RPCDebugInfo);
						}
					}
					break;
				}
			}
		}
#if !UE_BUILD_SHIPPING
#if STATS
		, FThreadStats::IsCollectingData() ? FString::Printf(TEXT("ClientExecReceivedRawData Type:%s"), *UEnum::GetValueAsString(RawDataType)) : FString()
#else
		, FString()
#endif
#endif
// GFrameCounter does not advance during MoviePlayer, so this game-thread handoff must use zero-frame delay.
		, 0
		);
	}
	RawRecords.SetNum(DeferredCount, EAllowShrinking::No);
	FScopeLock RestoreLock(&ClientEndpointHandshakeMutex);
	if (ExpectedClientSessionGeneration == ClientSessionGeneration.Load() && BatchSession == ActiveWireSessionId.Load())
	{
		// Only the worker appends arrivals. Reuse both buffers and keep any
		// records awaiting an archive in their original order.
		ReceivedObjDataList = MoveTemp(Objects);
		ReceivedRawDataList = MoveTemp(RawRecords);
	}
}

void FTsRepRunnable::ClientHandlePendingData()
{
	while (const auto* PendingData = PendingServerHelloData.Pop())
	{
		if (ClientResponseHelloToServer(
			PendingData->Port,
			PendingData->RequestNonce,
			PendingData->SocketGeneration,
			PendingData->Watermark,
			PendingData->Challenge) > 0)
		{
			++ClientProfileInfo.RequestHandshakeCount;
		}
		delete PendingData;
	}
}
uint16 FTsRepRunnable::ClientGenerateValidPort()
{
	// The server derives the authoritative secondary endpoint from the UDP source address. Keep the
	// deprecated advertised port at zero so reconnects cannot reuse a stale observation.
	return 0;
}

int32 FTsRepRunnable::ClientResponseHelloToServer(
	const uint16 ReceivedCode,
	const uint64 RequestNonce,
	const uint64 SocketGeneration,
	const uint8 Watermark,
	const FGuid& Challenge)
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (bIncompatibleKickCommitted)
	{
		return 0;
	}
	if (!TsRepClientStartupPolicy::CanUsePrimaryEndpoint(
		ClientSocketPrimarySessionToken, ClientPrimarySessionToken, bIncompatibleKickCommitted) ||
		ServerEndpointPrimarySessionToken != ClientPrimarySessionToken)
	{
		return 0;
	}
	if (!ClientEndpointHandshakeState.CanSendProof(
		RequestNonce, SocketGeneration, Challenge))
	{
		return 0;
	}
	const bool bRefreshingProof = ClientEndpointHandshakeState.IsProofRefresh(
		RequestNonce, SocketGeneration, Challenge);
	// A proof changes the wire session and its server-side receipt owner. Normally the
	// request path already checked this, but enforce the invariant at the final boundary
	// too so no future request path can clear an in-flight reliable RPC silently. A later
	// same-nonce challenge can republish the server admission generation as well.
	if (FTsRep::Cache().ReliableRPCs.NumPending() > 0)
	{
		if (bRefreshingProof)
		{
			// Retain the original proof and its retry budget while its reliable calls
			// are outstanding. This newer challenge cannot safely replace that route.
			ClientEndpointHandshakeState.CompleteProof(
				RequestNonce, SocketGeneration, Challenge, false,
				FPlatformTime::Seconds());
			return 0;
		}
		FailClientSecondaryStartup(TEXT("TsRep.ReliableRPCRebindPending"));
		return 0;
	}
	FTsRep::Cache().ServerWatermark = Watermark;
	// Now respond to the Server, Finish handshake process.
	const int32 BytesSent = ClientSendMessageLocked(
		Msg_HandShake, ServerPort.Load(), -1, FNetworkGUID(), Challenge, RequestNonce);
	if (!ClientEndpointHandshakeState.CompleteProof(
		RequestNonce, SocketGeneration, Challenge, BytesSent > 0,
		FPlatformTime::Seconds()) || BytesSent <= 0)
	{
		return 0;
	}
	if (bRefreshingProof)
	{
		// A newly consumed challenge may publish a new server admission generation
		// even on the same UDP endpoint and wire. Revoke the previous receive epoch
		// before clearing its buffers and arranging a fresh game-thread activation.
		ActiveWireSessionId.Store(0);
	}
	// Exact validation, proof send, request consumption, and reset side effects are serialized
	// against a replacement primary installing a new bootstrap credential.
	ClientDestroyReceivedBuffer();
	ClientListenPort = ReceivedCode;
		if (GIsTsRepThreadDebugEnabled)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("[Handshake - Client[%d] Step 2] Received Available Port [%u] from the Server, Sent [%d] bytes, respond to the Hello request from Server[%s]."),
				ServerPort.Load(),
				ReceivedCode,
				BytesSent,
				*ServerEndpoint.ToString());
		}
		// Reset to avoid Sent Request again.
		ClientTryReconnectTime = FPlatformTime::Seconds();
		// Reset packet tracking so the DiscontinuityDetector cache does not produce
		// bogus gap requests against the server's freshly-reset packet sequence.
		PacketIDManager.Reset();
		FTsRep::Cache().CachedLastPacketID = 0;
		FTsRep::Cache().CachedLastDividedPacketID = 0;
		FTsRep::Instance().TsRepDividedPacketManager.ResetForSession(RequestNonce);
		FTsRep::Cache().ReliableRPCs.Reset();
		bClientReliableRPCStallPauseActive = false;
		// Exact proof completion starts a fresh receive-format watchdog epoch even for a same-primary
		// rebind that did not install a new bootstrap secret first.
		ConsecutiveCorruptMarkerCount = 0;
		bCorruptMarkerKickSent = false;
		ConsecutiveCRC16MismatchCount = 0;
		bCRC16BreakerTripped = false;
		// Reserve a fresh generation immediately, but publish the proven nonce on the game thread.
		// That serializes activation after any predecessor gameplay task already executing/queued there;
		// packets arriving in this short window remain blocked by ActiveWireSessionId == 0.
		ClientSessionGeneration.IncrementExchange();
		const uint32 ReservedSessionGeneration = ClientSessionGeneration.Load();
		PendingWireSessionActivationId = RequestNonce;
		PendingWireSessionActivationSocketGeneration = SocketGeneration;
		PendingWireSessionActivationGeneration = ReservedSessionGeneration;
		FTsRepRunnable* const ExpectedMainRunnable = this;
		FTsRep::Task().AddDelayTask(
			[ExpectedMainRunnable, RequestNonce, SocketGeneration, ReservedSessionGeneration]()
			{
				if (!FTsRep::IsValid())
				{
					return;
				}
				FTsRepRunnable* const MainRunnable = FTsRep::Thread()[ERepFun_Main];
				if (!MainRunnable || MainRunnable != ExpectedMainRunnable)
				{
					return;
				}
				FScopeLock CommitLock(&MainRunnable->ClientEndpointHandshakeMutex);
				const bool bOwnsPendingActivation =
					MainRunnable->PendingWireSessionActivationId == RequestNonce &&
					MainRunnable->PendingWireSessionActivationSocketGeneration == SocketGeneration &&
					MainRunnable->PendingWireSessionActivationGeneration == ReservedSessionGeneration;
				if (!bOwnsPendingActivation)
				{
					return;
				}
				if (MainRunnable->ClientSessionGeneration.Load() != ReservedSessionGeneration ||
					MainRunnable->ActiveWireSessionId.Load() != 0 ||
					MainRunnable->bPlayingReplay || MainRunnable->bIncompatibleKickCommitted ||
					!MainRunnable->ClientEndpointHandshakeState.IsSocketActive() ||
					MainRunnable->ClientEndpointHandshakeState.GetSocketGeneration() != SocketGeneration)
				{
					MainRunnable->PendingWireSessionActivationId = 0;
					MainRunnable->PendingWireSessionActivationSocketGeneration = 0;
					MainRunnable->PendingWireSessionActivationGeneration = 0;
					return;
				}
				MainRunnable->ActiveWireSessionId.Store(RequestNonce);
				MainRunnable->PendingWireSessionActivationId = 0;
				MainRunnable->PendingWireSessionActivationSocketGeneration = 0;
				MainRunnable->PendingWireSessionActivationGeneration = 0;
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[Reliability][Client] Endpoint session [%llu] activated on the game thread for generation [%u]."),
					RequestNonce, ReservedSessionGeneration);
			}
#if !UE_BUILD_SHIPPING
			, FString::Printf(TEXT("Activate endpoint session %llu"), RequestNonce)
#endif
			, 0);
	return BytesSent;
}

void FTsRepRunnable::ClientDestroyReceivedBuffer()
{
	for (const auto& Item : ReceivedRawDataList)
	{
		Item->Clear();
	}
	ReceivedRawDataList.Empty();
	ReceivedObjDataList.Empty();
	// NetLag entries own the same payload objects but live outside ReceivedObjDataList. Keeping them
	// across a proof would re-inject an old-session object update after the new endpoint is active.
	NetLagClientObjDeferredQueue.Empty();
	ConsecutiveGlobalSchemaEnvelopeFailureCount.Store(0);
	ConsecutivePlayerSchemaEnvelopeFailureCount.Store(0);
}

void FTsRepRunnable::ClientHandlePendingAckedBuffer()
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (!ClientSocket || bPlayingReplay || ActiveWireSessionId.Load() == 0)
	{
		return;
	}

	const double NowSeconds = FPlatformTime::Seconds();
	const double HeartbeatSeconds = FTsRep::Cache().ClientGameThreadHeartbeatSeconds.Load();
	if (bReconnectWatchdogPausedForMapLoad || TsRepClientHandshakePolicy::ShouldPauseProofRetryForStall(
		HeartbeatSeconds, NowSeconds, static_cast<double>(GClientProofRetryStallPauseSeconds)))
	{
		if (!bClientReliableRPCStallPauseActive)
		{
			bClientReliableRPCStallPauseActive = true;
			FTsRep::Cache().ReliableRPCs.PauseTimeoutWindows(NowSeconds);
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[RPC Resend] Pausing reliable-RPC timeouts: heartbeat_age=%.1fs map_load=%d primary=[%llu]."),
				HeartbeatSeconds > 0.0 ? NowSeconds - HeartbeatSeconds : 0.0,
				bReconnectWatchdogPausedForMapLoad ? 1 : 0, ClientPrimarySessionToken);
		}
		return;
	}
	if (bClientReliableRPCStallPauseActive)
	{
		// Restart on recovery, not on entry: the stall can outlast the timeout.
		// Keep spent retries and let the next receive batch process queued ACKs.
		FTsRep::Cache().ReliableRPCs.RestartTimeoutWindows(NowSeconds);
		bClientReliableRPCStallPauseActive = false;
		return;
	}

	const auto FailLifetime = [this]()
	{
		FRPCPendingInfo Pending;
		FTsRep::Cache().ReliableRPCs.GetOldestPendingInfo(Pending);
		FailClientSecondaryStartup(FString::Printf(
			TEXT("TsRep.ReliableRPCLifetimeExceeded ID[%u] MsgId[%u] total_tries[%d] age[%.3fs]"),
			Pending.Id, Pending.MsgId, Pending.TotalTryCount, Pending.AgeSeconds));
	};
	if (FTsRep::Cache().ReliableRPCs.CheckLifetimeLimit())
	{
		FailLifetime();
		return;
	}
	const auto HandleTerminalFailure = [this, &FailLifetime]()
	{
		// A reliable object RPC can be rejected temporarily while a seamless-travel
		// target is being published. If the primary is still receiving traffic, keep
		// it and retry the same receipt IDs instead of treating a secondary-route
		// delivery delay as a lost player session. A silent primary still follows the
		// existing disconnect path for a genuine network failure.
		const double NowSeconds = FPlatformTime::Seconds();
		const uint32 LastReceiveSeconds = FTsRep::Cache().ClientReceivedRawPacketTimeSeconds.Load();
		const double ReceiveAgeSeconds = LastReceiveSeconds > 0
			? NowSeconds - static_cast<double>(LastReceiveSeconds)
			: -1.0;
		const float ReliableRPCTimeoutSeconds = FTsRep::Cache().GetTimeoutSecondsByLocalPing(GRPCAckedTimeoutSeconds);
		const int32 PendingReliableRPCs = FTsRep::Cache().ReliableRPCs.NumPending();
		uint32 PendingDatagramSize = 0;
		if (FTsRep::Cache().ReliableRPCs.CheckLifetimeLimit(NowSeconds))
		{
			FailLifetime();
			return;
		}
		if (HasRecentClientPrimaryReceive(NowSeconds))
		{
			FTsRep::Cache().ReliableRPCs.ResumeAfterTerminalFailure(NowSeconds);
			bClientReliableRPCStallPauseActive = false;
			FailToRequestHandshakeCount = 0;
			ClientTryReconnectTime = NowSeconds;
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[RPC Resend] Reliable RPC retry ceiling reached; primary is healthy, retaining it and restarting receipt retries. primary[%llu] socket_primary[%llu] endpoint_primary[%llu] server_port[%u] wire[%llu] session[%u] receive_age[%.3fs] timeout[%.3fs] pending[%d] receive_backlog[%d]."),
				ClientPrimarySessionToken, ClientSocketPrimarySessionToken, ServerEndpointPrimarySessionToken, ServerPort.Load(),
				ActiveWireSessionId.Load(), ClientSessionGeneration.Load(),
				ReceiveAgeSeconds, ReliableRPCTimeoutSeconds, PendingReliableRPCs,
				ClientSocket && ClientSocket->HasPendingData(PendingDatagramSize) ? 1 : 0);
			return;
		}
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[RPC Resend] Reliable RPC retry ceiling reached with no recent primary traffic; closing primary [%llu] socket_primary[%llu] endpoint_primary[%llu] server_port[%u] wire[%llu] session[%u] receive_age[%.3fs] timeout[%.3fs] pending[%d] receive_backlog[%d]."),
			ClientPrimarySessionToken, ClientSocketPrimarySessionToken, ServerEndpointPrimarySessionToken, ServerPort.Load(),
			ActiveWireSessionId.Load(), ClientSessionGeneration.Load(),
			ReceiveAgeSeconds, ReliableRPCTimeoutSeconds, PendingReliableRPCs,
			ClientSocket && ClientSocket->HasPendingData(PendingDatagramSize) ? 1 : 0);
		FailClientSecondaryStartup(TEXT("TsRep.ReliableRPCFailure"));
	};
	if (FTsRep::Cache().ReliableRPCs.HasTerminalFailure())
	{
		HandleTerminalFailure();
		return;
	}

	// Continue byte-identical retries through inbound inactivity. The tracker
	// has a finite retry ceiling and fails this exact primary when it expires.
	// Get the oldest timed-out RPC buffer and resend it. The timeout is resolved
	// here (ping-scaled) and passed in, keeping the tracker free of connection policy.
	const float ReliableRPCTimeoutSeconds = FTsRep::Cache().GetTimeoutSecondsByLocalPing(GRPCAckedTimeoutSeconds);
	uint32 PendingDatagramSize = 0;
	bool bReceiveBacklog = ClientSocket->HasPendingData(PendingDatagramSize);
#if WITH_DEV_AUTOMATION_TESTS
	if (ClientReliableReceiveBacklogForTests)
	{
		bReceiveBacklog = ClientReliableReceiveBacklogForTests();
	}
#endif
	REL_RPCID_TYPE TimeoutRPCID = 0;
	TArray<uint8> TimeoutBuffer;
	if (FTsRep::Cache().ReliableRPCs.DrainOldestTimedOut(
		ReliableRPCTimeoutSeconds, TimeoutRPCID, TimeoutBuffer, bReceiveBacklog))
	{
		int32 BytesSent = 0;
#if WITH_DEV_AUTOMATION_TESTS
		if (ClientReliableResendForTests)
		{
			BytesSent = ClientReliableResendForTests(TimeoutBuffer);
		}
		else
#endif
		{
			FTsRep::Instance().SendTo(ClientSocket, TimeoutBuffer.GetData(), TimeoutBuffer.Num(), BytesSent, *RemoteServerAddress);
		}

		if (BytesSent > 0)
		{
// Update client statistics.
			FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.ClientSentBytes += BytesSent;
			FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.ClientSentTimeSecond = FPlatformTime::Seconds();

			UE_LOG(LogTsRepThread, Log, TEXT("[RPC Resend] Resent timed-out RPC buffer RPCID[%u], Size[%d] bytes."),
				TimeoutRPCID, BytesSent);
		}
		else
		{
			UE_LOG(LogTsRepThread, Warning, TEXT("[RPC Resend] Failed to resend timed-out RPC buffer RPCID[%u]."),
				TimeoutRPCID);
		}
	}
	else if (FTsRep::Cache().ReliableRPCs.HasTerminalFailure())
	{
		// DrainOldestTimedOut 可能在本轮锁定终止状态，关闭前也必须检查主连接活性，
		// 避免首次达到重试上限时误断仍有流量的主连接。
		HandleTerminalFailure();
	}
}

bool FTsRepRunnable::ClientDeferReconnectForPendingReliableRPCs()
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	return ClientDeferReconnectForPendingReliableRPCsLocked();
}

bool FTsRepRunnable::ClientDeferReconnectForPendingReliableRPCsLocked()
{
	if (!ClientSocket || ClientSocketPrimarySessionToken != ClientPrimarySessionToken ||
		ServerEndpointPrimarySessionToken != ClientPrimarySessionToken ||
		ActiveWireSessionId.Load() == 0 || FTsRep::Cache().ReliableRPCs.NumPending() == 0)
	{
		return false;
	}
	// No proof attempt was made. Invalidate any queued generic reconnect failure
	// and let the reliable tracker make the bounded delivery/failure decision.
	FailToRequestHandshakeCount = 0;
	if (ReconnectFailedSent)
	{
		FTsRepCache& Cache = FTsRep::Cache();
		const uint32 FailureGeneration = Cache.ClientReconnectStateGeneration.Load();
		if (Cache.ClientReconnectFailureDeliveredGeneration.Load() != FailureGeneration)
		{
			Cache.ClientReconnectStateGeneration.IncrementExchange();
			ReconnectFailedSent = false;
		}
		// If the UI already received this failure, retain the flag so a later
		// accepted packet can deliver its matching ConnectionRecovered event.
	}
	return true;
}

// How stale the client game-thread heartbeat must be before the rep worker stops charging the
// endpoint-proof and reliable-RPC retry budgets. Those budgets detect an unresponsive *peer*;
// while our own game thread is blocked we simply cannot observe the peer, so expiring either
// budget there kills a healthy connection. Observed stalls are 19-60 s
// (BlockTillLevelStreamingCompleted on a room transition), against a normal frame of a few ms,
// so 5 s separates the two cleanly.
// 0 disables the pause and restores the pre-fix behaviour.
float GClientProofRetryStallPauseSeconds = 5.0f;
FAutoConsoleVariableRef CVarClientProofRetryStallPauseSeconds(
	TEXT("tsrep.ClientProofRetryStallPauseSeconds"),
	GClientProofRetryStallPauseSeconds,
	TEXT("Pause the client endpoint-proof and reliable-RPC retry budgets while the game thread has not ticked for this many seconds. 0 disables."),
	ECVF_Default
);

// A secondary proof is confirmed by a downstream TsRep frame, but the primary UNet connection is
// still authoritative for peer liveness. A busy primary can deliver the challenge and other control
// traffic while the secondary route is temporarily deferred or its confirmation frame is delayed.
// Do not close a healthy primary merely because the secondary proof retry ceiling was reached.
static bool HasRecentClientPrimaryReceive(const double NowSeconds)
{
	const uint32 LastReceiveSeconds = FTsRep::Cache().ClientReceivedRawPacketTimeSeconds.Load();
	if (LastReceiveSeconds == 0)
	{
		return false;
	}
	const double ReceiveAgeSeconds = NowSeconds - static_cast<double>(LastReceiveSeconds);
	return ReceiveAgeSeconds >= 0.0 &&
		ReceiveAgeSeconds <= FMath::Max(1.0, static_cast<double>(GClientSocketReconnectionTimeoutSeconds));
}

bool FTsRepRunnable::ClientTickUnconfirmedProof(
	const double NowSeconds, bool& bClientSentSomething)
{
	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	if (!ClientSocket || !TsRepClientStartupPolicy::CanUsePrimaryEndpoint(
			ClientSocketPrimarySessionToken, ClientPrimarySessionToken, bIncompatibleKickCommitted) ||
		ServerEndpointPrimarySessionToken != ClientPrimarySessionToken)
	{
		return true;
	}
	if (bReconnectWatchdogPausedForMapLoad)
	{
		return true;
	}
	// A long game-thread stall is not peer silence. BlockTillLevelStreamingCompleted runs outside
	// the PreLoadMap/PostLoadMapWithWorld window that bReconnectWatchdogPausedForMapLoad covers, so
	// a 44 s room-transition stall used to burn all 8 proof retries and close the connection. Hold
	// the budget at zero while stalled; the first tick after the stall clears resumes with a full
	// budget and sends immediately.
	{
		const double HeartbeatSeconds = FTsRep::Cache().ClientGameThreadHeartbeatSeconds.Load();
		if (TsRepClientHandshakePolicy::ShouldPauseProofRetryForStall(
				HeartbeatSeconds, NowSeconds, static_cast<double>(GClientProofRetryStallPauseSeconds)))
		{
			// GetProofAttempt() > 0 means this stall interrupted a live budget; it also makes this
			// log fire once per stall, because the reset below zeroes the attempt.
			if (ClientEndpointHandshakeState.GetProofAttempt() > 0)
			{
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[Handshake - Client] Game thread stalled for %.1fs (heartbeat age); pausing endpoint proof retry budget at attempt %u/%u for primary [%llu]."),
					NowSeconds - HeartbeatSeconds, ClientEndpointHandshakeState.GetProofAttempt(),
					TsRepClientHandshakePolicy::MaxProofRetries, ClientPrimarySessionToken);
			}
			ClientEndpointHandshakeState.ResetProofAttempts();
			return true;
		}
	}
	uint64 RetryWireSessionId = ActiveWireSessionId.Load();
	if (RetryWireSessionId == 0 && PendingWireSessionActivationId != 0 &&
		PendingWireSessionActivationSocketGeneration ==
			ClientEndpointHandshakeState.GetSocketGeneration() &&
		PendingWireSessionActivationGeneration == ClientSessionGeneration.Load())
	{
		// The game-thread activation can trail the UDP send. Retrying the
		// same proof is still safe; no gameplay/receipt namespace is changed.
		RetryWireSessionId = PendingWireSessionActivationId;
	}
	if (RetryWireSessionId == 0 && ClientEndpointHandshakeState.HasUnconfirmedProof())
	{
		FailClientSecondaryStartup(TEXT("TsRep.EndpointProofActivationLost"));
		return false;
	}
	TsRepClientHandshakePolicy::FProofRetry Retry;
	const TsRepClientHandshakePolicy::EProofRetryResult Result =
		ClientEndpointHandshakeState.BeginProofRetry(
			RetryWireSessionId, NowSeconds, Retry);
	if (Result == TsRepClientHandshakePolicy::EProofRetryResult::Exhausted)
	{
		if (HasRecentClientPrimaryReceive(NowSeconds))
		{
			// The primary connection is alive, so this is a secondary-route confirmation delay rather
			// than proof that the player lost the server. Restart only the bounded proof budget; keep the
			// exact nonce/challenge/socket so a delayed route publication can still confirm this attempt.
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Handshake - Client] Endpoint proof is still unconfirmed after %u retries, but the primary is receiving traffic; retaining the primary and restarting the proof budget. primary[%llu] receive_age[%.3fs]."),
				TsRepClientHandshakePolicy::MaxProofRetries,
				ClientPrimarySessionToken,
				NowSeconds - static_cast<double>(FTsRep::Cache().ClientReceivedRawPacketTimeSeconds.Load()));
			ClientEndpointHandshakeState.ResetProofAttempts();
			FailToRequestHandshakeCount = 0;
			ClientTryReconnectTime = NowSeconds;
			return true;
		}
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Handshake - Client] Endpoint proof remained unconfirmed after %u exact retries; closing primary [%llu]."),
			TsRepClientHandshakePolicy::MaxProofRetries, ClientPrimarySessionToken);
		FailClientSecondaryStartup(TEXT("TsRep.EndpointProofUnconfirmed"));
		return false;
	}
	if (Result != TsRepClientHandshakePolicy::EProofRetryResult::Retry)
	{
		return true;
	}
	// This is a retransmission only. Do not change the wire session, receive buffers,
	// C2S receipt namespace, or activation generation. The server treats an already
	// accepted exact-wire proof as an idempotent duplicate.
	const int32 BytesSent = ClientSendMessageLocked(
		Msg_HandShake, ServerPort.Load(), -1, FNetworkGUID(),
		Retry.Challenge, Retry.RequestNonce);
	bClientSentSomething |= BytesSent > 0;
	UE_LOG(LogTsRepThread, Log,
		TEXT("[Handshake - Client] Retried endpoint proof nonce[%llu] socket_generation[%llu] attempt[%u] sent_bytes[%d]."),
		Retry.RequestNonce, Retry.SocketGeneration, Retry.Attempt, BytesSent);
	return true;
}

int32 FTsRepRunnable::ClientRequestHelloFromServer(const uint16 PendingClientPort)
{
	using namespace TsRepClientHandshakePolicy;
	// No gameplay packet is authoritative while an endpoint proof is pending. Exact retries retain
	// the same nonce, but stale packets from the previously proven route remain blocked throughout.
	{
		FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
		if (!TsRepClientStartupPolicy::CanUsePrimaryEndpoint(
				ClientSocketPrimarySessionToken, ClientPrimarySessionToken, bIncompatibleKickCommitted) ||
			ServerEndpointPrimarySessionToken != ClientPrimarySessionToken)
		{
			// The predecessor's socket/receipts may survive briefly after a new
			// primary is installed. They cannot trigger a failure of that successor.
			return 0;
		}
		if (PendingWireSessionActivationId != 0)
		{
			return 0;
		}
		if (ClientEndpointHandshakeState.HasUnconfirmedProof())
		{
			return 0;
		}
		// Serialize this decision with ClientSendServerRPC's handshake lock. The server
		// gives a new proof an empty receipt window, so abandoning an unACKed packet
		// here would make a reliable call disappear without a delivery outcome.
		if (FTsRep::Cache().ReliableRPCs.NumPending() > 0)
		{
			if (ClientDeferReconnectForPendingReliableRPCsLocked())
			{
				return 0;
			}
			FailClientSecondaryStartup(TEXT("TsRep.ReliableRPCRebindPending"));
			return 0;
		}
		if (ActiveWireSessionId.Exchange(0) != 0)
		{
			ClientSessionGeneration.IncrementExchange();
		}
	}
	ClientDestroyReceivedBuffer();
	FTsRep::Instance().TsRepDividedPacketManager.Clear();
	FTsRep::Cache().ReliableRPCs.Reset();
	auto SendRequestLocked = [this, PendingClientPort](const FPortRequest& Request)
	{
		const int32 BytesSent = ClientSendMessageLocked(
			Msg_Port, ServerPort.Load(), PendingClientPort, FNetworkGUID(), FGuid(),
			Request.RequestNonce, Request.BootstrapSecret);
		if (BytesSent > 0)
		{
			ClientListenPort = PendingClientPort;
			if (GIsTsRepThreadDebugEnabled)
			{
				UE_LOG(LogTsRepThread, Log,
					TEXT("[Handshake - Client[%d] Step 1] Sent Port request[%d] nonce[%llu]."),
					ServerPort.Load(), PendingClientPort, Request.RequestNonce);
			}
		}
		return BytesSent > 0 ? BytesSent : 0;
	};

	{
		FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
		FPortRequest ExistingRequest;
		const EBeginPortRequestResult ExistingResult =
			ClientEndpointHandshakeState.BeginOrReusePortRequest(0, ExistingRequest);
		if (ExistingResult == EBeginPortRequestResult::Retry)
		{
			// Exact retries deliberately retain both the socket endpoint and request nonce.
			return SendRequestLocked(ExistingRequest);
		}
		if (ExistingResult == EBeginPortRequestResult::ProofPending ||
			!ClientEndpointHandshakeState.HasBootstrapSecret())
		{
			return 0;
		}
	}

	// No request is outstanding. Refresh an aged/error socket before allocating the nonce that
	// will be bound to its generation; a recent healthy socket remains untouched.
	if (!ReCreateClientSocket(ServerEndpoint, ServerEndpointPrimarySessionToken)) return 0;
	FGuid RequestGuid;
	uint64 FreshRequestNonce = 0;
	do
	{
		RequestGuid = FGuid::NewGuid();
		FreshRequestNonce =
			(static_cast<uint64>(RequestGuid.A) << 32) |
			static_cast<uint64>(RequestGuid.B);
		if (FreshRequestNonce == 0)
		{
			FreshRequestNonce =
				(static_cast<uint64>(RequestGuid.C) << 32) |
				static_cast<uint64>(RequestGuid.D);
		}
	}
	while (FreshRequestNonce == 0);

	FScopeLock HandshakeLock(&ClientEndpointHandshakeMutex);
	FPortRequest NewRequest;
	if (ClientEndpointHandshakeState.BeginOrReusePortRequest(
		FreshRequestNonce, NewRequest) != EBeginPortRequestResult::Fresh)
	{
		return 0;
	}
	return SendRequestLocked(NewRequest);
}

void FTsRepRunnable::ServerAck_RawData(const EServerRawDataType RawDataType,const uint8 PropertyIndex) const
{
	EClientSendMessageType MsgType = Msg_GlobalAck;
	if (RawDataType == EServerRawDataType::DataType_PlayerSpecify_Reliable)
	{
		MsgType = Msg_PlayerSpecifyAck;
	}
	if (ClientSendMessage(MsgType, ServerPort.Load(), PropertyIndex) > 0)
	{
		if (GIsTsRepThreadDebugEnabled)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("[Ack][Global Scope, %s] Sent Ack for Property Index[%d], Client[%d]."),
				*UEnum::GetValueAsString(RawDataType),
				PropertyIndex,
				ServerPort.Load());
		}
	}
}

void FTsRepRunnable::ServerAck(const FNetworkGUID InObjGUID, const uint8 PropertyIndex) const
{
	if (!GIsReliableMechanismEnabled) return;

	if (ClientSendMessage(Msg_ObjSpecifyAck, ServerPort.Load(), PropertyIndex, InObjGUID) > 0)
	{
		if (GIsTsRepThreadDebugEnabled)
		{
			UE_LOG(LogTsRepThread, Log, TEXT("[Ack] Sent Ack for GUID [%s], Property Index[%d], Client[%d]."),
				   *InObjGUID.ToString(),
				   PropertyIndex,
				   ServerPort.Load());
		}
	}
}
