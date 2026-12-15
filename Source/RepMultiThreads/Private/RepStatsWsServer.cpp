// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "RepStatsWsServer.h"

#if !UE_BUILD_SHIPPING
#include "RepStatsPlayerPingDelta.h"
#include "TsRep.h"
#include "Sockets.h"
#include "SocketSubsystem.h"
#include "Misc/SecureHash.h"
#include "Misc/Base64.h"
#include "Misc/Compression.h"
#include "HAL/PlatformProcess.h"

// Raw payload enqueued by the game thread; the worker thread serializes+compresses+frames+sends it.
// Kept out of the public header (forward-declared there) so the player-ping delta structs stay
// private to this module. All fields are plain value types (no UObject pointers), safe to copy
// across the SPSC queue boundary. Unused fields stay default-empty (no allocation).
struct FPendingStatsInput
{
	enum class EKind : uint8
	{
		Stats,
		PlayerPingsSnapshot,
		PlayerPingsDelta,
		BandwidthRecords,
		ClientBandwidthRecords,
	} Kind = EKind::Stats;

	// EKind::Stats
	FTsRepNetProfileInfo StatsData;

	// EKind::PlayerPingsSnapshot / PlayerPingsDelta (one of these is populated)
	TMap<uint64, FRepStatsPlayerPingState> PlayerPingSnapshot;
	FRepStatsPlayerPingDeltaBatch PlayerPingDeltaBatch;
	uint64 Sequence = 0;
	double NowSeconds = 0.0;

	// EKind::BandwidthRecords / ClientBandwidthRecords (one of these is populated)
	TArray<FBandwidthProfileSingleData> BandwidthRecords;
	TArray<FClientBandwidthRecord> ClientBandwidthRecords;
};

// -------------------------------------------------------------------
// Console variables.
// -------------------------------------------------------------------

static TAutoConsoleVariable<int32> CVarWsEnable(
	TEXT("tsrep.WsDebug.Enable"),
	0,
	TEXT("Enable WebSocket diagnostics on 127.0.0.1 for local development tools. Disabled by default."),
	ECVF_Default
);

static TAutoConsoleVariable<int32> CVarWsPort(
	TEXT("tsrep.WsDebug.Port"),
	9876,
	TEXT("WebSocket 服务器监听端口（默认 9876）"),
	ECVF_Default
);

static TAutoConsoleVariable<int32> CVarWsClientPort(
	TEXT("tsrep.WsDebug.ClientPort"),
	9877,
	TEXT("客户端（接收端）Rep Stats WebSocket 服务器监听端口（默认 9877）。与服务端端口分开，便于在单机同时跑服务端(9876)与客户端(9877)两个面板。"),
	ECVF_Default
);

static TAutoConsoleVariable<float> CVarWsInterval(
	TEXT("tsrep.WsDebug.Interval"),
	0.1f,
	TEXT("统计数据广播最小间隔（秒，默认 0.1）"),
	ECVF_Default
);

static TAutoConsoleVariable<float> CVarWsPlayerPingsInterval(
	TEXT("tsrep.WsDebug.PlayerPingsInterval"),
	1.0f,
	TEXT("玩家 Ping/位置 数据广播最小间隔（秒，默认 1.0）。该数据帧独立于统计帧，按更低频率推送以节省带宽。"),
	ECVF_Default
);

static TAutoConsoleVariable<float> CVarWsPlayerPingsForceResend(
	TEXT("tsrep.WsDebug.PlayerPingsForceResend"),
	30.0f,
	TEXT("玩家 Ping/位置 完整恢复快照间隔（秒，默认 30.0）。普通更新使用最多 10 条的增量帧；新浏览器握手会立即触发快照。"),
	ECVF_Default
);

// Stream filters — per-frame gates that let a dashboard subscribe to only the tabs it cares about.
// Set by EnableNetProfile's StreamMask (server-side: Stats/PlayerPings/BandwidthRecords) or by the
// editor toolbar checkboxes. Send*BandwidthRecords is read on the client (Client RX tab). Each
// defaults to 1 so legacy 2-arg EnableNetProfile callers keep broadcasting every stream.
static TAutoConsoleVariable<int32> CVarWsSendStats(
	TEXT("tsrep.WsDebug.SendStats"),
	1,
	TEXT("是否广播 Stats 帧。0=不发送 1=发送（默认）。由 EnableNetProfile 的 StreamMask bit0 设置。"),
	ECVF_Default
);

static TAutoConsoleVariable<int32> CVarWsSendPlayerPings(
	TEXT("tsrep.WsDebug.SendPlayerPings"),
	1,
	TEXT("是否广播 玩家 Ping/位置 帧。0=不发送 1=发送（默认）。由 EnableNetProfile 的 StreamMask bit1 设置。"),
	ECVF_Default
);

static TAutoConsoleVariable<int32> CVarWsSendBandwidthRecords(
	TEXT("tsrep.WsDebug.SendBandwidthRecords"),
	1,
	TEXT("是否广播 服务端带宽明细记录（Bandwidth Viewer Tab）。0=不发送 1=发送（默认）。由 EnableNetProfile 的 StreamMask bit2 设置。关闭时仍会排空缓存以避免记录无限堆积。"),
	ECVF_Default
);

static TAutoConsoleVariable<int32> CVarWsSendClientBandwidthRecords(
	TEXT("tsrep.WsDebug.SendClientBandwidthRecords"),
	1,
	TEXT("是否广播 客户端（接收端）带宽明细记录（Client RX Tab）。0=不发送 1=发送（默认）。仅客户端实例读取；由编辑器工具栏勾选框设置。关闭时仍会排空缓存以避免记录无限堆积。"),
	ECVF_Default
);

// Keep FTsRep::Cache().bBandwidthRecordsStreamEnabled in sync with the bit2 CVar so the
// server-side D_BandwidthData push sites can short-circuit when the Bandwidth Viewer tab is
// filtered out, instead of producing records that BroadcastBandwidthRecords discards anyway.
// The callback fires on Set() from SetNetProfileStreamMask and on direct console toggling; both
// run on the game thread, so the TAtomic write is race-free w.r.t. the rep-thread reads.
// Wrapped in a static-init helper because a bare expression statement is not legal at namespace
// scope. CVarWsSendBandwidthRecords is defined above in this TU, so it is already constructed
// when this constructor runs; the lambda only touches FTsRep::Cache() when the CVar later changes.
namespace
{
struct FBandwidthStreamFlagSync
{
	FBandwidthStreamFlagSync()
	{
		CVarWsSendBandwidthRecords.AsVariable()->SetOnChangedCallback(FConsoleVariableDelegate::CreateLambda(
			[](IConsoleVariable* ChangedCVar)
			{
				FTsRep::Cache().bBandwidthRecordsStreamEnabled = (ChangedCVar->GetInt() != 0);
			}));
	}
} G_BandwidthStreamFlagSync;
}

namespace
{
	constexpr uint8 CompressedMagic[4] = { 'R', 'S', 'C', '1' };

	TMap<uint64, FRepStatsPlayerPingState> BuildPlayerPingStates(
		const TMap<uint64, uint8>& PlayerPings,
		const TMap<uint64, FIntVector>& PlayerLocations)
	{
		TMap<uint64, FRepStatsPlayerPingState> Result;
		Result.Reserve(PlayerPings.Num());
		for (const TPair<uint64, uint8>& Pair : PlayerPings)
		{
			FRepStatsPlayerPingState& State = Result.Add(Pair.Key);
			State.Ping = Pair.Value;
			if (const FIntVector* Location = PlayerLocations.Find(Pair.Key))
			{
				State.Location = *Location;
				State.bHasLocation = true;
			}
		}
		return Result;
	}

	void AppendPlayerPingJson(FString& Out, const uint64 PlayerId, const FRepStatsPlayerPingState& State)
	{
		Out += FString::Printf(
			TEXT("{\"uid\":%llu,\"ping\":%u,\"x\":%d,\"y\":%d,\"z\":%d,\"hasLoc\":%s}"),
			PlayerId,
			State.Ping,
			State.Location.X,
			State.Location.Y,
			State.Location.Z,
			State.bHasLocation ? TEXT("1") : TEXT("0"));
	}

	FString SerializePlayerPingSnapshot(
		const TMap<uint64, FRepStatsPlayerPingState>& Players,
		const uint64 Sequence,
		const double Now)
	{
		FString Items;
		Items.Reserve(Players.Num() * 64);
		bool bFirst = true;
		for (const TPair<uint64, FRepStatsPlayerPingState>& Pair : Players)
		{
			if (!bFirst) Items += TEXT(",");
			bFirst = false;
			AppendPlayerPingJson(Items, Pair.Key, Pair.Value);
		}
		return FString::Printf(
			TEXT("{\"type\":\"player_pings\",\"mode\":\"snapshot\",\"seq\":%llu,\"ts\":%.3f,\"PlayerPings\":[%s]}"),
			Sequence, Now, *Items);
	}

	FString SerializePlayerPingDelta(
		const FRepStatsPlayerPingDeltaBatch& Batch,
		const uint64 Sequence,
		const double Now)
	{
		FString Upserts;
		Upserts.Reserve(Batch.Upserts.Num() * 64);
		for (int32 Index = 0; Index < Batch.Upserts.Num(); ++Index)
		{
			if (Index > 0) Upserts += TEXT(",");
			AppendPlayerPingJson(Upserts, Batch.Upserts[Index].PlayerId, Batch.Upserts[Index].State);
		}

		FString Removed;
		Removed.Reserve(Batch.RemovedPlayerIds.Num() * 16);
		for (int32 Index = 0; Index < Batch.RemovedPlayerIds.Num(); ++Index)
		{
			if (Index > 0) Removed += TEXT(",");
			Removed += FString::Printf(TEXT("%llu"), Batch.RemovedPlayerIds[Index]);
		}

		return FString::Printf(
			TEXT("{\"type\":\"player_pings\",\"mode\":\"delta\",\"seq\":%llu,\"ts\":%.3f,\"PlayerPings\":[%s],\"RemovedPlayerUids\":[%s]}"),
			Sequence, Now, *Upserts, *Removed);
	}
}

// -------------------------------------------------------------------
// Construction and destruction.
// -------------------------------------------------------------------

FRepStatsWsServer::FRepStatsWsServer()
	: PlayerPingDeltaState(MakeUnique<FRepStatsPlayerPingDeltaState>())
{
	bStopRequested = false;
}

FRepStatsWsServer::~FRepStatsWsServer()
{
	Shutdown();
}

// -------------------------------------------------------------------
// Lifecycle.
// -------------------------------------------------------------------

void FRepStatsWsServer::Startup(int32 InListenPort, const TCHAR* InThreadName)
{
	bStopRequested = false;
	ListenPort = InListenPort;
	Thread = FRunnableThread::Create(this, InThreadName, 0, TPri_BelowNormal);
}

void FRepStatsWsServer::Shutdown()
{
	bStopRequested = true;
	if (Thread)
	{
		Thread->WaitForCompletion();
		delete Thread;
		Thread = nullptr;
	}
}

// -------------------------------------------------------------------
// FRunnable interface.
// -------------------------------------------------------------------

bool FRepStatsWsServer::Init()
{
	return true;
}

uint32 FRepStatsWsServer::Run()
{
	ISocketSubsystem* SS = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!SS) return 0;

	while (!bStopRequested)
	{
// When disabled, release the listen Socket and sleep.
		if (!CVarWsEnable.GetValueOnAnyThread())
		{
			bListening.Store(false);
			PendingStatsInputs.Empty();
			if (ListenSocket)
			{
				ListenSocket->Close();
				SS->DestroySocket(ListenSocket);
				ListenSocket = nullptr;
// Disconnect all clients.
				for (FClientState& C : Clients)
				{
					C.Socket->Close();
					SS->DestroySocket(C.Socket);
				}
				Clients.Empty();
				UE_LOG(LogNet, Log, TEXT("[RepStatsWsServer] 已停止监听"));
			}
			FPlatformProcess::Sleep(0.5f);
			continue;
		}

// First enable or restart: create the listen Socket.
		if (!ListenSocket)
		{
// Prefer the port supplied at startup; <=0 falls back to the server port CVar.
			const int32 Port = ListenPort > 0 ? ListenPort : CVarWsPort.GetValueOnAnyThread();
			if (Port < 1 || Port > MAX_uint16)
			{
				UE_LOG(LogNet, Warning, TEXT("[RepStatsWsServer] Invalid local debug port %d"), Port);
				FPlatformProcess::Sleep(1.0f);
				continue;
			}
			ListenSocket = SS->CreateSocket(NAME_Stream, TEXT("RepStatsWsListen"), FNetworkProtocolTypes::IPv4);
			if (!ListenSocket)
			{
				UE_LOG(LogNet, Warning, TEXT("[RepStatsWsServer] 创建监听 Socket 失败"));
				FPlatformProcess::Sleep(1.0f);
				continue;
			}

			// Never expose player or traffic diagnostics on a network interface.
			TSharedRef<FInternetAddr> Addr = SS->CreateInternetAddr(FNetworkProtocolTypes::IPv4);
			Addr->SetLoopbackAddress();
			Addr->SetPort(Port);
			if (!Addr->IsValid() || !ListenSocket->SetNonBlocking(true) ||
				!ListenSocket->Bind(*Addr) || !ListenSocket->Listen(8))
			{
				UE_LOG(LogNet, Warning, TEXT("[RepStatsWsServer] 绑定/监听端口 %d 失败"), Port);
				SS->DestroySocket(ListenSocket);
				ListenSocket = nullptr;
				FPlatformProcess::Sleep(2.0f);
				continue;
			}
			bListening.Store(true);
			UE_LOG(LogNet, Log, TEXT("[RepStatsWsServer] Listening on ws://127.0.0.1:%d"), Port);
		}

// 1. Accept new connections.
		{
			bool bHasPendingConn = false;
			if (ListenSocket->HasPendingConnection(bHasPendingConn) && bHasPendingConn)
			{
				FSocket* NewSock = ListenSocket->Accept(TEXT("WsBrowser"));
				if (NewSock)
				{
					NewSock->SetNonBlocking(true);
					FClientState CS;
					CS.Socket = NewSock;
					Clients.Add(MoveTemp(CS));
				}
			}
		}

// 2. Complete handshakes and clean up disconnected clients.
		for (int32 i = Clients.Num() - 1; i >= 0; i--)
		{
			FClientState& C = Clients[i];

			if (C.bFailed)
			{
				C.Socket->Close();
				SS->DestroySocket(C.Socket);
				Clients.RemoveAt(i);
				continue;
			}

			if (!C.bHandshakeDone)
			{
				TryHandshake(C);
			}
		}

// 3. Broadcast queued messages to all clients that completed the handshake.
		{
			// Drain per-client backlog from previous iterations (non-blocking sockets can
			// short-write under kernel buffer pressure; those bytes wait here until the kernel
			// makes room). We do this before queuing new frames so frames stay roughly in order.
			constexpr int32 kPerClientBacklogCapBytes = 4 * 1024 * 1024; // 4 MB hard cap
			for (int32 i = Clients.Num() - 1; i >= 0; i--)
			{
				FClientState& C = Clients[i];
				if (!C.bHandshakeDone) continue;
				if (C.SendBacklog.Num() == 0) continue;

				int32 Sent = 0;
				const bool bOk = C.Socket->Send(C.SendBacklog.GetData(), C.SendBacklog.Num(), Sent);
				if (!bOk)
				{
					// Real disconnect. bOk=true with Sent<N is just backpressure and is handled below.
					C.Socket->Close();
					SS->DestroySocket(C.Socket);
					C.bFailed = true;
					continue;
				}
				if (Sent > 0)
				{
					C.SendBacklog.RemoveAt(0, Sent, EAllowShrinking::No);
				}
			}
			Clients.RemoveAll([](const FClientState& C) { return C.bFailed; });

			// Drain raw inputs from the game thread and do ALL the CPU-heavy work here on the
			// worker: JSON serialization + zlib compression + WS frame build. The game thread only
			// took cheap value copies and enqueued. This keeps the stat system from spending game-
			// thread time on the very JSON/zlib work it is measuring.
			TUniquePtr<FPendingStatsInput> Input;
			while (PendingStatsInputs.Dequeue(Input))
			{
				FString Json;
				switch (Input->Kind)
				{
				case FPendingStatsInput::EKind::Stats:
					Json = SerializeStats(Input->StatsData);
					break;
				case FPendingStatsInput::EKind::PlayerPingsSnapshot:
					Json = SerializePlayerPingSnapshot(Input->PlayerPingSnapshot, Input->Sequence, Input->NowSeconds);
					break;
				case FPendingStatsInput::EKind::PlayerPingsDelta:
					Json = SerializePlayerPingDelta(Input->PlayerPingDeltaBatch, Input->Sequence, Input->NowSeconds);
					break;
				case FPendingStatsInput::EKind::BandwidthRecords:
					StringDict.Reset();
					Json = SerializeBandwidthRecords(Input->BandwidthRecords);
					break;
				case FPendingStatsInput::EKind::ClientBandwidthRecords:
					StringDict.Reset();
					Json = SerializeClientBandwidthRecords(Input->ClientBandwidthRecords);
					break;
				}

				TArray<uint8> Payload;
				TArray<uint8> Frame = BuildCompressedPayload(Json, Payload)
					? MakeWsBinaryFrame(Payload)
					: MakeWsTextFrame(Json);

				for (int32 i = Clients.Num() - 1; i >= 0; i--)
				{
					FClientState& C = Clients[i];
					if (!C.bHandshakeDone) continue;

					// If the client already has unsent bytes queued, just append; the next loop
					// iteration drains the backlog. This keeps frames in order — never write
					// new frame ahead of an unfinished old one — and avoids interleaving.
					if (C.SendBacklog.Num() > 0)
					{
						if (C.SendBacklog.Num() + Frame.Num() > kPerClientBacklogCapBytes)
						{
							// Slow client; drop it rather than balloon memory.
							UE_LOG(LogNet, Warning,
								TEXT("[RepStatsWsServer] Client backlog cap %d B exceeded; dropping connection"),
								kPerClientBacklogCapBytes);
							C.Socket->Close();
							SS->DestroySocket(C.Socket);
							C.bFailed = true;
							continue;
						}
						C.SendBacklog.Append(Frame);
						continue;
					}

					int32 Sent = 0;
					const bool bOk = C.Socket->Send(Frame.GetData(), Frame.Num(), Sent);
					if (!bOk)
					{
						// Real disconnect. bOk=true with Sent<N is normal backpressure on a
						// non-blocking socket — handle that by buffering the remainder.
						C.Socket->Close();
						SS->DestroySocket(C.Socket);
						C.bFailed = true;
						continue;
					}
					if (Sent < Frame.Num())
					{
						const int32 Remaining = Frame.Num() - Sent;
						if (Remaining > kPerClientBacklogCapBytes)
						{
							UE_LOG(LogNet, Warning,
								TEXT("[RepStatsWsServer] Single frame remainder %d B exceeds backlog cap; dropping connection"),
								Remaining);
							C.Socket->Close();
							SS->DestroySocket(C.Socket);
							C.bFailed = true;
							continue;
						}
						C.SendBacklog.Append(Frame.GetData() + Sent, Remaining);
					}
				}
// Remove clients that failed.
				Clients.RemoveAll([](const FClientState& C) { return C.bFailed; });
			}
		}

		FPlatformProcess::Sleep(0.02f);
	}

// Shutdown: release all resources.
	bListening.Store(false);
	ISocketSubsystem* CleanSS = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	for (FClientState& C : Clients)
	{
		C.Socket->Close();
		CleanSS->DestroySocket(C.Socket);
	}
	Clients.Empty();

	if (ListenSocket)
	{
		ListenSocket->Close();
		CleanSS->DestroySocket(ListenSocket);
		ListenSocket = nullptr;
	}

	return 0;
}

void FRepStatsWsServer::Stop()
{
	bStopRequested = true;
}

// -------------------------------------------------------------------
// Called by the game thread.
// -------------------------------------------------------------------

void FRepStatsWsServer::BroadcastStats(const FTsRepNetProfileInfo& InStats)
{
	if (!bListening.Load() || !CVarWsEnable.GetValueOnGameThread()) return;
	if (!CVarWsSendStats.GetValueOnGameThread()) return;
	if (!FTsRep::IsValid()) return;

	const double Now = FPlatformTime::Seconds();
	if (Now - LastBroadcastTime < static_cast<double>(CVarWsInterval.GetValueOnGameThread())) return;
	LastBroadcastTime = Now;

	// Game thread only takes a cheap value copy; the worker does the (expensive) JSON + zlib work.
	auto Input = MakeUnique<FPendingStatsInput>();
	Input->Kind = FPendingStatsInput::EKind::Stats;
	Input->StatsData = InStats;
	PendingStatsInputs.Enqueue(MoveTemp(Input));
}

void FRepStatsWsServer::BroadcastPlayerPings()
{
	if (!bListening.Load() || !CVarWsEnable.GetValueOnGameThread())
	{
		bPlayerPingStreamResetPending = true;
		return;
	}
	// Stream filtered out: request a reset so the next call (when the filter clears) emits a fresh
	// snapshot instead of a delta against a stale baseline. Mirrors the WsDebug-off path above.
	if (!CVarWsSendPlayerPings.GetValueOnGameThread())
	{
		bPlayerPingStreamResetPending = true;
		return;
	}
	if (!FTsRep::IsValid()) return;

	if (bPlayerPingStreamResetPending)
	{
		PlayerPingDeltaState->Reset();
		bPlayerPingsEverSent = false;
		LastPlayerPingsThrottleTime = 0.0;
		LastPlayerPingsSnapshotTime = 0.0;
		bPlayerPingStreamResetPending = false;
	}

	const double Now = FPlatformTime::Seconds();
	const uint64 HandshakeGeneration = CompletedHandshakeGeneration.Load();
	const bool bNewDashboardConnected = HandshakeGeneration != LastObservedHandshakeGeneration;
	const float EffectiveInterval = FMath::Max(0.1f, CVarWsPlayerPingsInterval.GetValueOnGameThread());
	const float RecoverySnapshotInterval = FMath::Max(EffectiveInterval, CVarWsPlayerPingsForceResend.GetValueOnGameThread());
	const bool bRecoverySnapshotDue = bPlayerPingsEverSent
		&& Now - LastPlayerPingsSnapshotTime >= static_cast<double>(RecoverySnapshotInterval);
	if (!bNewDashboardConnected && !bRecoverySnapshotDue
		&& bPlayerPingsEverSent
		&& Now - LastPlayerPingsThrottleTime < static_cast<double>(EffectiveInterval))
	{
		return;
	}
	LastPlayerPingsThrottleTime = Now;

	const TMap<uint64, uint8> PlayerPings = FTsRep::Cache().GetPlayerPings();
	const TMap<uint64, FIntVector> PlayerLocations = FTsRep::Cache().GetPlayerLocationsForDebug();
	const TMap<uint64, FRepStatsPlayerPingState> CurrentPlayers = BuildPlayerPingStates(PlayerPings, PlayerLocations);
	PlayerPingDeltaState->Reconcile(CurrentPlayers);

	// Decide snapshot vs delta on the game thread (cheap: small maps), then enqueue the chosen
	// payload for the worker to serialize + compress. The delta state machine stays here because
	// it owns the sequence/published-state that must advance exactly once per send.
	FRepStatsPlayerPingDeltaBatch DeltaBatch;
	const bool bSendSnapshot = !bPlayerPingsEverSent || bNewDashboardConnected || bRecoverySnapshotDue;
	if (bSendSnapshot)
	{
		// snapshot path — nothing to select
	}
	else
	{
		DeltaBatch = PlayerPingDeltaState->SelectBatch(10);
		if (DeltaBatch.IsEmpty())
		{
			return;
		}
	}

	auto Input = MakeUnique<FPendingStatsInput>();
	Input->Sequence = PlayerPingDeltaState->NextSequence();
	Input->NowSeconds = Now;
	if (bSendSnapshot)
	{
		Input->Kind = FPendingStatsInput::EKind::PlayerPingsSnapshot;
		Input->PlayerPingSnapshot = CurrentPlayers;
	}
	else
	{
		Input->Kind = FPendingStatsInput::EKind::PlayerPingsDelta;
		// Copy (not move): DeltaBatch is still needed for CommitBatch below.
		Input->PlayerPingDeltaBatch = DeltaBatch;
	}
	PendingStatsInputs.Enqueue(MoveTemp(Input));

	if (bSendSnapshot)
	{
		PlayerPingDeltaState->CommitSnapshot(CurrentPlayers);
		LastObservedHandshakeGeneration = HandshakeGeneration;
		LastPlayerPingsSnapshotTime = Now;
	}
	else
	{
		PlayerPingDeltaState->CommitBatch(DeltaBatch);
	}
	bPlayerPingsEverSent = true;
}

void FRepStatsWsServer::BroadcastBandwidthRecords()
{
	if (!bListening.Load() || !CVarWsEnable.GetValueOnGameThread()) return;
	if (!FTsRep::IsValid()) return;

	// Drain records accumulated since the last broadcast (cheap move under the mutex).
	TArray<FBandwidthProfileSingleData> Records;
	{
		FScopeLock Lock(&FTsRep::Cache().BandwidthRecordsMutex);
		Records = MoveTemp(FTsRep::Cache().BandwidthRecords_GameThread);
		FTsRep::Cache().BandwidthRecords_GameThread.Reset();
	}

	if (Records.Num() == 0) return;

	// Stream filtered out: discard the drained records so they don't pile up while the tab is off.
	if (!CVarWsSendBandwidthRecords.GetValueOnGameThread()) return;

	// Enqueue raw records; the worker resets StringDict + serializes + compresses + sends.
	auto Input = MakeUnique<FPendingStatsInput>();
	Input->Kind = FPendingStatsInput::EKind::BandwidthRecords;
	Input->BandwidthRecords = MoveTemp(Records);
	PendingStatsInputs.Enqueue(MoveTemp(Input));
}

void FRepStatsWsServer::BroadcastClientBandwidthRecords()
{
	if (!bListening.Load() || !CVarWsEnable.GetValueOnGameThread()) return;
	if (!FTsRep::IsValid()) return;

	// Drain client-side records accumulated since the last broadcast (cheap move under the mutex).
	TArray<FClientBandwidthRecord> Records;
	{
		FScopeLock Lock(&FTsRep::Cache().ClientBandwidthRecordsMutex);
		Records = MoveTemp(FTsRep::Cache().ClientBandwidthRecords_GameThread);
		FTsRep::Cache().ClientBandwidthRecords_GameThread.Reset();
	}

	if (Records.Num() == 0) return;

	// Stream filtered out: discard the drained records so they don't pile up while the tab is off.
	if (!CVarWsSendClientBandwidthRecords.GetValueOnGameThread()) return;

	// Enqueue raw records; the worker resets StringDict + serializes + compresses + sends.
	auto Input = MakeUnique<FPendingStatsInput>();
	Input->Kind = FPendingStatsInput::EKind::ClientBandwidthRecords;
	Input->ClientBandwidthRecords = MoveTemp(Records);
	PendingStatsInputs.Enqueue(MoveTemp(Input));
}

// -------------------------------------------------------------------
// WebSocket handshake.
// -------------------------------------------------------------------

bool FRepStatsWsServer::TryHandshake(FClientState& Client)
{
// Read the HTTP upgrade request without blocking.
	uint8 Buf[4096] = {};
	int32 BytesRead = 0;
	const bool bRecv = Client.Socket->Recv(Buf, sizeof(Buf) - 1, BytesRead, ESocketReceiveFlags::None);

	if (!bRecv || BytesRead <= 0) return false;

	Buf[BytesRead] = 0;
	Client.RecvBuffer += UTF8_TO_TCHAR(reinterpret_cast<const char*>(Buf));

// Wait for complete HTTP headers, ending with \r\n\r\n.
	if (!Client.RecvBuffer.Contains(TEXT("\r\n\r\n"))) return false;

// Extract Sec-WebSocket-Key.
	const FString Key = ExtractWsKey(Client.RecvBuffer);
	if (Key.IsEmpty())
	{
		UE_LOG(LogNet, Warning, TEXT("[RepStatsWsServer] 无效的 WebSocket 升级请求"));
		Client.bFailed = true;
		return false;
	}

// Calculate Sec-WebSocket-Accept and send the 101 response.
	const FString AcceptKey = CalcWsAccept(Key);
	const FString Response  = FString::Printf(
		TEXT("HTTP/1.1 101 Switching Protocols\r\n"
		     "Upgrade: websocket\r\n"
		     "Connection: Upgrade\r\n"
		     "Sec-WebSocket-Accept: %s\r\n\r\n"),
		*AcceptKey
	);

	FTCHARToUTF8 Conv(*Response);
	int32 Sent = 0;
	Client.Socket->Send(reinterpret_cast<const uint8*>(Conv.Get()), Conv.Length(), Sent);

	Client.bHandshakeDone = true;
	++CompletedHandshakeGeneration;
	Client.RecvBuffer.Empty();
	UE_LOG(LogNet, Log, TEXT("[RepStatsWsServer] 浏览器已连接，当前客户端数: %d"), Clients.Num());
	return true;
}

FString FRepStatsWsServer::ExtractWsKey(const FString& HttpRequest)
{
	const FString Marker = TEXT("Sec-WebSocket-Key: ");
	int32 Start = HttpRequest.Find(Marker, ESearchCase::IgnoreCase);
	if (Start == INDEX_NONE) return FString();

	Start += Marker.Len();
	int32 End = HttpRequest.Find(TEXT("\r\n"), ESearchCase::IgnoreCase, ESearchDir::FromStart, Start);
	if (End == INDEX_NONE) return FString();

	return HttpRequest.Mid(Start, End - Start).TrimStartAndEnd();
}

FString FRepStatsWsServer::CalcWsAccept(const FString& ClientKey)
{
	// RFC 6455: Base64(SHA1(key + GUID))
	const FString Combined = ClientKey + TEXT("258EAFA5-E914-47DA-95CA-C5AB0DC85B11");
	FTCHARToUTF8 CombinedUtf8(*Combined);

	uint8 Hash[20] = {};
	FSHA1::HashBuffer(CombinedUtf8.Get(), CombinedUtf8.Length(), Hash);

	TArray<uint8> HashArr;
	HashArr.Append(Hash, 20);
	return FBase64::Encode(HashArr);
}

// -------------------------------------------------------------------
// WebSocket framing: text frame, server to client, without a mask.
// -------------------------------------------------------------------

TArray<uint8> FRepStatsWsServer::MakeWsTextFrame(const FString& Text)
{
	FTCHARToUTF8 Conv(*Text);
	const uint8* Payload    = reinterpret_cast<const uint8*>(Conv.Get());
	const int32  PayloadLen = Conv.Length();

	TArray<uint8> Frame;
	Frame.Reserve(PayloadLen + 10);

	// Byte 0: FIN=1, opcode=1(text)
	Frame.Add(0x81);

// Byte 1(+): payload length; the server does not set the mask bit.
	if (PayloadLen < 126)
	{
		Frame.Add(static_cast<uint8>(PayloadLen));
	}
	else if (PayloadLen < 65536)
	{
		Frame.Add(0x7E);
		Frame.Add(static_cast<uint8>(PayloadLen >> 8));
		Frame.Add(static_cast<uint8>(PayloadLen & 0xFF));
	}
	else
	{
		Frame.Add(0x7F);
		// PayloadLen is int32; shifting it by >= 32 is undefined behavior. Widen to uint64
		// before the loop so shift counts up to 56 are well-defined and the high 4 length
		// bytes are correctly zero (bit 63 must also be 0 per RFC 6455 §5.2).
		const uint64 PayloadLen64 = static_cast<uint64>(PayloadLen);
		for (int32 i = 7; i >= 0; i--)
		{
			Frame.Add(static_cast<uint8>((PayloadLen64 >> (i * 8)) & 0xFF));
		}
	}

	Frame.Append(Payload, PayloadLen);
	return Frame;
}

TArray<uint8> FRepStatsWsServer::MakeWsBinaryFrame(const TArray<uint8>& Payload)
{
	const int32 PayloadLen = Payload.Num();

	TArray<uint8> Frame;
	Frame.Reserve(PayloadLen + 10);

	// Byte 0: FIN=1, opcode=2(binary)
	Frame.Add(0x82);

// Byte 1(+): payload length; the server does not set the mask bit.
	if (PayloadLen < 126)
	{
		Frame.Add(static_cast<uint8>(PayloadLen));
	}
	else if (PayloadLen < 65536)
	{
		Frame.Add(0x7E);
		Frame.Add(static_cast<uint8>(PayloadLen >> 8));
		Frame.Add(static_cast<uint8>(PayloadLen & 0xFF));
	}
	else
	{
		Frame.Add(0x7F);
		// PayloadLen is int32; shifting it by >= 32 is undefined behavior. Widen to uint64
		// before the loop so shift counts up to 56 are well-defined and the high 4 length
		// bytes are correctly zero (bit 63 must also be 0 per RFC 6455 §5.2).
		const uint64 PayloadLen64 = static_cast<uint64>(PayloadLen);
		for (int32 i = 7; i >= 0; i--)
		{
			Frame.Add(static_cast<uint8>((PayloadLen64 >> (i * 8)) & 0xFF));
		}
	}

	Frame.Append(Payload);
	return Frame;
}

bool FRepStatsWsServer::BuildCompressedPayload(const FString& JsonText, TArray<uint8>& OutPayload)
{
	OutPayload.Reset();

	FTCHARToUTF8 Utf8(*JsonText);
	const int32 UncompressedSize = Utf8.Length();
	if (UncompressedSize <= 0 || UncompressedSize > MAX_uint32)
	{
		return false;
	}

	const int32 MaxCompressedSize = FCompression::CompressMemoryBound(NAME_Zlib, UncompressedSize);
	if (MaxCompressedSize <= 0)
	{
		return false;
	}

	TArray<uint8> Compressed;
	Compressed.SetNumUninitialized(MaxCompressedSize);
	int32 CompressedSize = MaxCompressedSize;

	const bool bCompressed = FCompression::CompressMemory(
		NAME_Zlib,
		Compressed.GetData(),
		CompressedSize,
		reinterpret_cast<const uint8*>(Utf8.Get()),
		UncompressedSize
	);

	if (!bCompressed || CompressedSize <= 0)
	{
		return false;
	}

// If compression does not save enough space, use a text frame to avoid extra CPU and protocol overhead.
	if (CompressedSize + 8 >= UncompressedSize)
	{
		return false;
	}

	Compressed.SetNum(CompressedSize, EAllowShrinking::No);

	OutPayload.SetNumUninitialized(8 + CompressedSize);
	OutPayload[0] = CompressedMagic[0];
	OutPayload[1] = CompressedMagic[1];
	OutPayload[2] = CompressedMagic[2];
	OutPayload[3] = CompressedMagic[3];

	const uint32 OriginalSize32 = static_cast<uint32>(UncompressedSize);
	OutPayload[4] = static_cast<uint8>((OriginalSize32 >> 0) & 0xFF);
	OutPayload[5] = static_cast<uint8>((OriginalSize32 >> 8) & 0xFF);
	OutPayload[6] = static_cast<uint8>((OriginalSize32 >> 16) & 0xFF);
	OutPayload[7] = static_cast<uint8>((OriginalSize32 >> 24) & 0xFF);

	FMemory::Memcpy(OutPayload.GetData() + 8, Compressed.GetData(), CompressedSize);
	return true;
}

// -------------------------------------------------------------------
// JSON serialization.
// -------------------------------------------------------------------

FString FRepStatsWsServer::SerializeBandwidthRecords(const TArray<FBandwidthProfileSingleData>& Records)
{
	// First pass: build dictionary and collect all strings to compress
	for (const FBandwidthProfileSingleData& R : Records)
	{
		StringDict.GetOrAddIndex(R.ObjName);
		StringDict.GetOrAddIndex(R.ParentObjName);
		StringDict.GetOrAddIndex(R.DebugStr);
	}

	// Second pass: serialize records using dictionary indices
	FString Items;
	Items.Reserve(Records.Num() * 150); // Average size per record is smaller with compression
	for (int32 i = 0; i < Records.Num(); ++i)
	{
		const FBandwidthProfileSingleData& R = Records[i];
		if (i > 0) Items += TEXT(",");

		const uint8 RDT = static_cast<uint8>(R.RawDataType);
		const uint32 ObjIdx = StringDict.GetOrAddIndex(R.ObjName);
		const uint32 ParIdx = StringDict.GetOrAddIndex(R.ParentObjName);
		const uint32 DbgIdx = StringDict.GetOrAddIndex(R.DebugStr);

		Items += FString::Printf(
			TEXT("{"
				"\"rdt\":%u,"
				"\"sz\":%llu,"
				"\"ts\":%.3f,"
				"\"fps\":%.1f,"
				"\"cpu\":%.2f,"
				"\"mem\":%.1f,"
				"\"o\":%u,"
				"\"p\":%u,"
				"\"pid\":%llu,"
				"\"fpid\":%llu,"
				"\"dist\":%.1f,"
				"\"d\":%u"
				"}"),
			RDT,
			(uint64)R.DataSize,
			R.TimeSeconds,
			R.FPS,
			R.CPUUsage,
			R.MemoryUsage,
			ObjIdx,
			ParIdx,
			R.ToPlayerUniqueId,
			R.FromPlayerUniqueId,
			R.Distance,
			DbgIdx
		);
	}

	return FString::Printf(
		TEXT("{\"type\":\"bw_records\",\"ts\":%.3f,\"dict\":%s,\"records\":[%s]}"),
		FPlatformTime::Seconds(),
		*StringDict.ToJSON(),
		*Items
	);
}

FString FRepStatsWsServer::SerializeClientBandwidthRecords(const TArray<FClientBandwidthRecord>& Records)
{
	// First pass: register the only string field (ObjName) and the debug string into the dictionary.
	for (const FClientBandwidthRecord& R : Records)
	{
		StringDict.GetOrAddIndex(R.ObjName);
		StringDict.GetOrAddIndex(R.DebugStr);
	}

	// Second pass: serialize records using dictionary indices for strings.
	FString Items;
	Items.Reserve(Records.Num() * 120);
	for (int32 i = 0; i < Records.Num(); ++i)
	{
		const FClientBandwidthRecord& R = Records[i];
		if (i > 0) Items += TEXT(",");

		const uint8 RDT = static_cast<uint8>(R.RawDataType);
		const uint32 ObjIdx = StringDict.GetOrAddIndex(R.ObjName);
		const uint32 DbgIdx = StringDict.GetOrAddIndex(R.DebugStr);

		Items += FString::Printf(
			TEXT("{"
				"\"rdt\":%u,"
				"\"sz\":%u,"
				"\"ts\":%.3f,"
				"\"fps\":%.1f,"
				"\"cpu\":%.2f,"
				"\"mem\":%.1f,"
				"\"dsport\":%u,"
				"\"guid\":%llu,"
				"\"pkt\":%u,"
				"\"own\":%u,"
				"\"o\":%u,"
				"\"d\":%u"
				"}"),
			RDT,
			R.DataSize,
			R.TimeSeconds,
			R.FPS,
			R.CPUUsage,
			R.MemoryUsage,
			R.FromDSPort,
			R.NetGUID,
			R.BunchPacketID,
			R.OwnerType,
			ObjIdx,
			DbgIdx
		);
	}

	return FString::Printf(
		TEXT("{\"type\":\"client_bw_records\",\"ts\":%.3f,\"dict\":%s,\"records\":[%s]}"),
		FPlatformTime::Seconds(),
		*StringDict.ToJSON(),
		*Items
	);
}

FString FRepStatsWsServer::SerializeStats(const FTsRepNetProfileInfo& S)
{
	return FString::Printf(
		TEXT("{\"ts\":%.3f,")
		TEXT("\"NumBytesSent\":%llu,\"NumBytesReceived\":%llu,")
		TEXT("\"NumBytesOptimized\":%llu,\"NumBytesDrop\":%llu,")
		TEXT("\"NumPackets\":%llu,\"NumBunches\":%llu,")
		TEXT("\"NumRPCsDrop\":%llu,\"NumCachedRawData\":%llu,")
		TEXT("\"NumCachedDividedPacketData\":%llu,\"NumPendingResentRawData\":%llu,")
		TEXT("\"NumResetClientConnection\":%llu,\"NumPendingResentDividedPacketData\":%llu,")
		TEXT("\"NumDeferredDividedResend\":%d,\"NumDeferredRawResend\":%d,")
		TEXT("\"NumClients\":%d,\"MSLimitationPerConnection\":%d,")
		TEXT("\"PerConnRepCostMaxMs\":%.3f,\"PerConnRepCostAvgMs\":%.3f,")
		TEXT("\"PerConnRepCostPeakMs\":%.3f,\"PerTickTotalCostMs\":%.3f,\"PerTickSteadyCostMs\":%.3f,\"PerTickTotalCostPeakMs\":%.3f,")
		TEXT("\"PerConnRepBudgetHitCount\":%d,\"PerConnRepSampledPlayers\":%d,")
		TEXT("\"PerConnRepSpikeCount\":%d,\"PerConnRepSpikePeakMs\":%.3f,")
		TEXT("\"RepTickPeriodMs\":%.3f,")
		TEXT("\"MinBudgetConfiguredMs\":%.3f,\"PerConnBudgetConfiguredMs\":%.3f,\"OverallBudgetConfiguredMs\":%.3f,")
		TEXT("\"PerConnRepCostAvgPeakMs\":%.3f,\"SuggestedMinBudgetMs\":%.3f,")
		TEXT("\"SuggestedPerConnBudgetMs\":%.3f,\"SuggestedOverallBudgetMs\":%.3f,")
		TEXT("\"RepBudgetSaturationPercent\":%.1f,")
		TEXT("\"TimeBudgetMode\":%d,\"BudgetPoolSkippedPlayers\":%d,\"BudgetPartiallyProcessedPlayers\":%d,")
		TEXT("\"BudgetUnreliableRPCDrops\":%llu,\"BudgetPropertyDeferrals\":%llu,\"BudgetPropertyDeferredBytes\":%llu,")
		TEXT("\"SharedPoolSpentMs\":%.3f,\"SharedPoolRemainingMs\":%.3f,")
		TEXT("\"VariablesPerConnRepCostPeakMs\":%.3f,\"VariablesPerTickSteadyCostMs\":%.3f,\"VariablesPerTickTotalCostPeakMs\":%.3f,")
		TEXT("\"VariablesSuggestedPerConnBudgetMs\":%.3f,\"VariablesSuggestedOverallBudgetMs\":%.3f,\"VariablesRepBudgetSaturationPercent\":%.1f,")
		TEXT("\"VariablesBudgetPoolSkippedPlayers\":%d,\"VariablesSharedPoolSpentMs\":%.3f,\"VariablesSharedPoolRemainingMs\":%.3f,")
		TEXT("\"RPCPerConnRepCostPeakMs\":%.3f,\"RPCPerTickSteadyCostMs\":%.3f,\"RPCPerTickTotalCostPeakMs\":%.3f,")
		TEXT("\"RPCSuggestedPerConnBudgetMs\":%.3f,\"RPCSuggestedOverallBudgetMs\":%.3f,\"RPCRepBudgetSaturationPercent\":%.1f,")
		TEXT("\"RPCBudgetPoolSkippedPlayers\":%d,\"RPCSharedPoolSpentMs\":%.3f,\"RPCSharedPoolRemainingMs\":%.3f,")
		TEXT("\"NumNetworkObjects\":%d,\"NumActiveObjects\":%d,")
		TEXT("\"SocketEverConnected\":%d,\"SocketEverDisconnected\":%d,")
		TEXT("\"ObjGUIDCount\":%d,\"ObjTsRepArchiveCount\":%d,")
		TEXT("\"ActiveObjTsRepArchiveCount\":%d,\"PlayerTsRepArchiveCount\":%d,")
		TEXT("\"ObjAckedCount\":%lld,")
		TEXT("\"InvalidObjAckedCount\":%lld,")
		TEXT("\"PlayerAckedCount\":%lld,")
		TEXT("\"GlobalAckedCount\":%lld,")
		TEXT("\"ResendRatioPercent\":%d,")
		TEXT("\"NetGUIDAckedCount\":%lld,\"NetGUIDNotAckedCount\":%lld,")
		TEXT("\"UndoHandshakeCount\":%d,")
		TEXT("\"SentRPCCount\":%lld,\"SentRPCBytes\":%lld,")
		TEXT("\"SentDeNetGUIDBytes\":%lld,\"SentRequestNewlyAdded\":%lld,")
		TEXT("\"ReplayPacketsCount\":%lld,\"PushingCount\":%lld,")
		TEXT("\"ReplayCachesBytes\":%lld,")
		TEXT("\"ObjGridLocationSaveCount\":%lld,")
		TEXT("\"PlayerLocationSaveCount\":%lld,")
		TEXT("\"PlayerObjRelevancySaveCount\":%lld,")
		TEXT("\"NetLagActualAvgDelayMs\":%.3f,")
		TEXT("\"NetLossActualDropRatePercent\":%.3f,")
		// Reliability metrics (live-ops dashboard).
		TEXT("\"NumMissingReportsReceived\":%llu,\"NumMissingReportsIgnored\":%llu,")
		TEXT("\"NumDividedMissingReportsReceived\":%llu,\"NumDividedAckedReceived\":%llu,")
		TEXT("\"NumResendFetchFailed\":%llu,\"NumDividedResendFetchFailed\":%llu,")
		TEXT("\"NumDividedResendRetryLimitDropped\":%llu,")
		TEXT("\"MaxDeferredRawResendAgeMs\":%u,\"MaxResendRetryCountSeen\":%u,")
		TEXT("\"AggregateResendRatioPercent\":%d,")
		TEXT("\"ClientReportedGapEvents\":%llu,\"ClientReportedLargeGapEvents\":%llu,")
		TEXT("\"ClientReportedOutOfOrderReceives\":%llu,\"ClientReportedDeadlockEvents\":%llu,")
		TEXT("\"ClientReportedExpectedPackets\":%llu,\"ClientReportedMissingPackets\":%llu,")
		TEXT("\"ClientMissingRatePercent\":%.4f,")
		// Real-time loss gauge (sliding window, worst client). Replaces ClientMissingRatePercent as
		// the dashboard's "current loss" number -- the cumulative ratio above is a session average
		// polluted by the credit-back cap + uint16 wrap on reordering channels.
		TEXT("\"ClientRealTimeLossPercentMax\":%u,")
		// Seamless-travel obj-data hygiene metrics.
		TEXT("\"NumObjDataStreamResetOnTravel\":%llu,\"NumObjDataStreamResetPacketsPurged\":%llu,")
		TEXT("\"ClientReportedObjDataResolvedAfterWait\":%llu,\"ClientReportedObjDataGaveUpStale\":%llu,")
		TEXT("\"ClientReportedObjDataGaveUpUnresolved\":%llu,\"ClientReportedObjDataMaxResolveWaitMs\":%llu,")
		// Per-drain fairness-cap validation (tsrep.RawResendPerDrainCap / DividedResendPerDrainCap /
		// MissingReportPreCheckCap). Non-zero Caps = a heavy-loss player's burst was bounded this
		// interval; ReDeferred = packet volume carried to later drains.
		TEXT("\"NumRawResendFairnessCaps\":%llu,\"NumRawResendReDeferred\":%llu,")
		TEXT("\"NumDividedResendFairnessCaps\":%llu,\"NumDividedResendReDeferred\":%llu,")
		TEXT("\"NumMissingReportPreCheckCapped\":%llu}"),
		FPlatformTime::Seconds(),
		S.NumBytesSent,                    S.NumBytesReceived,
		S.NumBytesOptimized,               S.NumBytesDrop,
		S.NumPackets,                      S.NumBunches,
		S.NumRPCsDrop,                     S.NumCachedRawData,
		S.NumCachedDividedPacketData,      S.NumPendingResentRawData,
		S.NumResetClientConnection,        S.NumPendingResentDividedPacketData,
		S.NumDeferredDividedResend,        S.NumDeferredRawResend,
		S.NumClients,                      S.MSLimitationPerConnection,
		S.PerConnRepCostMaxMs,             S.PerConnRepCostAvgMs,
		S.PerConnRepCostPeakMs,            S.PerTickTotalCostMs,             S.PerTickSteadyCostMs,
		S.PerTickTotalCostPeakMs,
		S.PerConnRepBudgetHitCount,        S.PerConnRepSampledPlayers,
		S.PerConnRepSpikeCount,            S.PerConnRepSpikePeakMs,
		S.RepTickPeriodMs,
		S.MinBudgetConfiguredMs,           S.PerConnBudgetConfiguredMs,       S.OverallBudgetConfiguredMs,
		S.PerConnRepCostAvgPeakMs,         S.SuggestedMinBudgetMs,
		S.SuggestedPerConnBudgetMs,        S.SuggestedOverallBudgetMs,
		S.RepBudgetSaturationPercent,
		S.TimeBudgetMode,                  S.BudgetPoolSkippedPlayers,           S.BudgetPartiallyProcessedPlayers,
		S.BudgetUnreliableRPCDrops,        S.BudgetPropertyDeferrals,            S.BudgetPropertyDeferredBytes,
		S.SharedPoolSpentMs,               S.SharedPoolRemainingMs,
		S.VariablesPerConnRepCostPeakMs,   S.VariablesPerTickSteadyCostMs,       S.VariablesPerTickTotalCostPeakMs,
		S.VariablesSuggestedPerConnBudgetMs, S.VariablesSuggestedOverallBudgetMs, S.VariablesRepBudgetSaturationPercent,
		S.VariablesBudgetPoolSkippedPlayers, S.VariablesSharedPoolSpentMs,        S.VariablesSharedPoolRemainingMs,
		S.RPCPerConnRepCostPeakMs,         S.RPCPerTickSteadyCostMs,             S.RPCPerTickTotalCostPeakMs,
		S.RPCSuggestedPerConnBudgetMs,     S.RPCSuggestedOverallBudgetMs,        S.RPCRepBudgetSaturationPercent,
		S.RPCBudgetPoolSkippedPlayers,     S.RPCSharedPoolSpentMs,               S.RPCSharedPoolRemainingMs,
		S.NumNetworkObjects,               S.NumActiveObjects,
		S.SocketEverConnected,             S.SocketEverDisconnected,
		S.ObjGUIDCount,                    S.ObjTsRepArchiveCount,
		S.ActiveObjTsRepArchiveCount,      S.PlayerTsRepArchiveCount,
		S.ObjAckedCount,
		S.InvalidObjAckedCount,
		S.PlayerAckedCount,
		S.GlobalAckedCount,
		static_cast<int32>(S.ResendRatioPercent),
		S.NetGUIDAckedCount,               S.NetGUIDNotAckedCount,
		S.UndoHandshakeCount,
		S.SentRPCCount,                    S.SentRPCBytes,
		S.SentDeNetGUIDBytes,              S.SentRequestNewlyAdded,
		S.ReplayPacketsCount,              S.PushingCount,
		S.ReplayCachesBytes,
		S.ObjGridLocationSaveCount,
		S.PlayerLocationSaveCount,
		S.PlayerObjRelevancySaveCount,
		S.NetLagActualAvgDelayMs,
		S.NetLossActualDropRatePercent,
		S.NumMissingReportsReceived,       S.NumMissingReportsIgnored,
		S.NumDividedMissingReportsReceived, S.NumDividedAckedReceived,
		S.NumResendFetchFailed,            S.NumDividedResendFetchFailed,
		S.NumDividedResendRetryLimitDropped,
		S.MaxDeferredRawResendAgeMs,       S.MaxResendRetryCountSeen,
		static_cast<int32>(S.AggregateResendRatioPercent),
		S.ClientReportedGapEvents,         S.ClientReportedLargeGapEvents,
		S.ClientReportedOutOfOrderReceives, S.ClientReportedDeadlockEvents,
		S.ClientReportedExpectedPackets,   S.ClientReportedMissingPackets,
		(S.ClientReportedExpectedPackets > 0)
			? (static_cast<double>(S.ClientReportedMissingPackets) / static_cast<double>(S.ClientReportedExpectedPackets) * 100.0)
			: 0.0,
		S.ClientRealTimeLossPercentMax,
		S.NumObjDataStreamResetOnTravel,   S.NumObjDataStreamResetPacketsPurged,
		S.ClientReportedObjDataResolvedAfterWait, S.ClientReportedObjDataGaveUpStale,
		S.ClientReportedObjDataGaveUpUnresolved,   S.ClientReportedObjDataMaxResolveWaitMs,
		S.NumRawResendFairnessCaps,      S.NumRawResendReDeferred,
		S.NumDividedResendFairnessCaps,  S.NumDividedResendReDeferred,
		S.NumMissingReportPreCheckCapped
	);
}
#endif // !UE_BUILD_SHIPPING
