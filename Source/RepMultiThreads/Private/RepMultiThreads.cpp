// Copyright Epic Games, Inc. All Rights Reserved.

#include "RepMultiThreads.h"
#if UE_BUILD_DEVELOPMENT
#include "RmtBenchmarkCounters.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#endif
#include "TsRepThread.h"
#include "TsRep.h"
#include "TsRepRouter.h"
#include "RepStatsWsServer.h"
#include "Containers/Ticker.h"
#include "HAL/IConsoleManager.h"
#include "Engine/World.h"
#include "UObject/UObjectGlobals.h"
#include "GameNetDriver.h"
#include "GameFramework/PlayerState.h"
#include "GameFramework/PlayerController.h"

#define LOCTEXT_NAMESPACE "FRepMultiThreadsModule"

// GIsTsRepThreadStatEnabled is defined in TsRepThread.cpp.
extern bool GIsTsRepThreadStatEnabled;
// GClientBandwidthProfileEnabled is defined in TsRepThread_Client.cpp and controls client receiver-side bandwidth capture.
extern REPMULTITHREADS_API bool GClientBandwidthProfileEnabled;

// The client Rep Stats WebSocket port CVar is defined in RepStatsWsServer.cpp. Query it through the console here instead of defining it twice.
static int32 GetClientWsPort()
{
	static IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.WsDebug.ClientPort"));
	return CVar ? CVar->GetInt() : 9877;
}

void FRepMultiThreadsModule::StartupModule()
{
// Initialize the trigger hierarchy system.
	FTsRepTriggerHierarchy::Initialize();

// Register this ticker only on dedicated servers. WsServer is created lazily on first enable.
	if (IsRunningDedicatedServer())
	{
#if UE_BUILD_DEVELOPMENT
		FRmtBenchmarkCounters::bEnabled = FParse::Param(FCommandLine::Get(), TEXT("RmtBenchmark"));
#endif
		StatTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateRaw(this, &FRepMultiThreadsModule::OnStatsTick),
			0.0f
		);
	}
	else
	{
		// Client-only: bump the client world epoch on each world teardown so obj-specific packets
		// addressed to a previous (pre-seamless-travel) world's NetGUIDs are dropped immediately
		// instead of retried for the full window. Server worlds use a different lifecycle and the
		// epoch is meaningless there, so we only register on non-DS builds.
		WorldCleanupHandle = FWorldDelegates::OnWorldCleanup.AddRaw(this, &FRepMultiThreadsModule::OnWorldCleanup);
		PreLoadMapHandle = FCoreUObjectDelegates::PreLoadMap.AddRaw(this, &FRepMultiThreadsModule::OnPreLoadMap);
		PostLoadMapHandle = FCoreUObjectDelegates::PostLoadMapWithWorld.AddRaw(this, &FRepMultiThreadsModule::OnPostLoadMapWithWorld);

		// Client-only: register the receiver-side Rep Stats ticker. The client WS server is lazily
		// created on first enable, mirroring the server path. Gated at tick time by
		// tsrep.ClientBandwidthProfile.Enable + tsrep.WsDebug.Enable so it costs ~0 when off.
		ClientStatTickerHandle = FTSTicker::GetCoreTicker().AddTicker(
			FTickerDelegate::CreateRaw(this, &FRepMultiThreadsModule::OnClientStatsTick),
			0.0f
		);
	}
}

void FRepMultiThreadsModule::ShutdownModule()
{
	FTSTicker::GetCoreTicker().RemoveTicker(StatTickerHandle);
	FTSTicker::GetCoreTicker().RemoveTicker(ClientStatTickerHandle);

	if (WorldCleanupHandle.IsValid())
	{
		FWorldDelegates::OnWorldCleanup.Remove(WorldCleanupHandle);
		WorldCleanupHandle.Reset();
	}
	if (PreLoadMapHandle.IsValid())
	{
		FCoreUObjectDelegates::PreLoadMap.Remove(PreLoadMapHandle);
		PreLoadMapHandle.Reset();
	}
	if (PostLoadMapHandle.IsValid())
	{
		FCoreUObjectDelegates::PostLoadMapWithWorld.Remove(PostLoadMapHandle);
		PostLoadMapHandle.Reset();
	}
	FTsRep::Cache().bClientMapLoadInProgress = false;
	FTsRep::Cache().ClientGameThreadHeartbeatSeconds = 0.0;

	if (WsServer.IsValid())
	{
		WsServer->Shutdown();
		WsServer.Reset();
	}

	if (ClientWsServer.IsValid())
	{
		ClientWsServer->Shutdown();
		ClientWsServer.Reset();
	}

	// Stop the consumer while FTsRep is still valid because the router tick reads replication
	// state. Keep its closed runnable published while the producer threads unwind, then destroy it.
	FTsRepRouter::StopAndJoin();
	// Stop is intentionally unconditional and idempotent: IsValid() requires every configured
	// worker to be valid, so it is false during partial initialization even if other workers live.
	FTsRep::Stop();
	FTsRepRouter::FinalizeShutdown();
}

void FRepMultiThreadsModule::OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources)
{
	// Only game worlds matter; ignore editor/preview/inactive worlds so PIE and asset-preview
	// teardown don't spuriously trip the travel grace window.
	if (!World || (World->WorldType != EWorldType::Game && World->WorldType != EWorldType::PIE))
	{
		return;
	}
	if (!FTsRep::IsValid())
	{
		return;
	}
	FTsRep::Cache().ClientGameThreadHeartbeatSeconds = 0.0;
	FTsRep::Cache().OnClientWorldReset();
}

void FRepMultiThreadsModule::OnPreLoadMap(const FString& MapName)
{
	FTsRepCache& Cache = FTsRep::Cache();
	Cache.bClientMapLoadInProgress = true;
	Cache.ClientReconnectStateGeneration.IncrementExchange();
	UE_LOG(LogTsRepThread, Log, TEXT("[ReconnectWatchdog] Paused for map load: %s"), *MapName);
}

void FRepMultiThreadsModule::OnPostLoadMapWithWorld(UWorld* LoadedWorld)
{
	FTsRepCache& Cache = FTsRep::Cache();
	// Invalidate callbacks queued at any point during LoadMap before exposing the resumed state.
	Cache.ClientReconnectStateGeneration.IncrementExchange();
	Cache.bClientMapLoadInProgress = false;
	// This delegate runs on the game thread. Stamp it so a proof started immediately after map load
	// does not inherit a stale heartbeat from the previous world before the ticker's first callback.
	Cache.ClientGameThreadHeartbeatSeconds = FPlatformTime::Seconds();
	UE_LOG(LogTsRepThread, Log, TEXT("[ReconnectWatchdog] Map load complete; retry budget restarted: %s"),
		LoadedWorld ? *LoadedWorld->GetName() : TEXT("<null>"));
}

bool FRepMultiThreadsModule::OnStatsTick(float DeltaTime)
{
// Enable server stats debugging only on dedicated servers; clients ignore this path.
	if (!IsRunningDedicatedServer()) return true;

	if (!GIsTsRepThreadStatEnabled) return true;
	if (!FTsRep::IsValid())         return true;

// Lazy-load WsServer on first enable.
	if (!WsServer.IsValid())
	{
		WsServer = MakeUnique<FRepStatsWsServer>();
// Use the explicit server port; <=0 falls back to tsrep.WsDebug.Port.
		WsServer->Startup(-1, TEXT("RepStatsWsServer"));
	}

	auto Ret = FTsRep::Cache().NetProfileInfo_GameThread;
	if (FTsRep::Cache().NetDriver)
	{
		Ret.NumNetworkObjects = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver)->GetNetworkObjectsCount();
		Ret.NumActiveObjects = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver)->GetActiveObjectsCount();
	}

	WsServer->BroadcastStats(Ret);
	WsServer->BroadcastPlayerPings();
	WsServer->BroadcastBandwidthRecords();
	return true;
}

bool FRepMultiThreadsModule::OnClientStatsTick(float DeltaTime)
{
// Client-only. Dedicated servers should not register this ticker, but keep the guard as a defense.
	if (IsRunningDedicatedServer()) return true;

// Game-thread liveness stamp consumed by the rep worker's handshake budgets. This must run before
// every feature gate below: the stamp has to stay fresh even when the stats ticker is disabled,
// and its whole purpose is to go stale exactly when the game thread is blocked (level streaming,
// GC, a long hitch) so the rep worker pauses instead of expiring a healthy connection.
	if (FTsRep::IsValid())
	{
		FTsRep::Cache().ClientGameThreadHeartbeatSeconds = FPlatformTime::Seconds();
		// UE 5.8 owns the non-virtual compressed-ping setter. Snapshot the local
		// player's ping here so workers never need to inspect a player state.
		const UNetDriver* Driver = Cast<UNetDriver>(FTsRep::Cache().NetDriver);
		const UWorld* World = Driver ? Driver->GetWorld() : nullptr;
		const APlayerController* PC = World ? World->GetFirstPlayerController() : nullptr;
		const APlayerState* State = PC ? PC->GetPlayerState<APlayerState>() : nullptr;
		FTsRep::Cache().LocalClientPingMs = State ? uint16(State->GetCompressedPing()) * 4 : 0;
	}

// Collection and broadcast share one master switch. When off, the ring buffer stays empty, no WebSocket server is created, and the cost is nearly zero.
	if (!GClientBandwidthProfileEnabled) return true;
	if (!FTsRep::IsValid())              return true;

// Lazy-load the client WebSocket server on first enable and listen on ClientPort.
	if (!ClientWsServer.IsValid())
	{
		ClientWsServer = MakeUnique<FRepStatsWsServer>();
		ClientWsServer->Startup(GetClientWsPort(), TEXT("RepStatsWsClient"));
	}

	ClientWsServer->BroadcastClientBandwidthRecords();
	return true;
}

#undef LOCTEXT_NAMESPACE

IMPLEMENT_MODULE(FRepMultiThreadsModule, RepMultiThreads)
