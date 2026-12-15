// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"
#include "Containers/Ticker.h"

class FRepStatsWsServer;
class UWorld;

class FRepMultiThreadsModule : public IModuleInterface
{
public:
	/** IModuleInterface implementation */
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

private:
/** Game-thread ticker: read NetProfileInfo_GameThread and send it to the WebSocket server. */
	bool OnStatsTick(float DeltaTime);

	/**
* Client-only game-thread ticker: send receiver bandwidth records to the client WebSocket server (Client RX panel).
* Registered only on non-dedicated servers and gated by tsrep.ClientBandwidthProfile.Enable.
	 */
	bool OnClientStatsTick(float DeltaTime);

	/**
	 * Client-only world-cleanup handler. On a seamless travel the engine tears down the current
	 * world ("CleanupWorld for ...") before bringing up the next one. We use this to bump the
	 * client world epoch (FTsRepCache::OnClientWorldReset) so obj-specific packets addressed to the
	 * previous world's NetGUIDs are dropped immediately instead of retried for the full window.
	 */
	void OnWorldCleanup(UWorld* World, bool bSessionEnded, bool bCleanupResources);

	/** Pause the client reconnect watchdog while synchronous map loading can delay replication startup. */
	void OnPreLoadMap(const FString& MapName);

	/** Resume the client reconnect watchdog with a fresh retry budget after map loading. */
	void OnPostLoadMapWithWorld(UWorld* LoadedWorld);

/** Built-in WebSocket stats debugger server. */
	TUniquePtr<FRepStatsWsServer> WsServer;

/** Client receiver Rep Stats WebSocket server (listens on ClientPort; created only on non-dedicated servers). */
	TUniquePtr<FRepStatsWsServer> ClientWsServer;

/** Ticker handle removed during ShutdownModule. */
	FTSTicker::FDelegateHandle StatTickerHandle;

/** Client stats ticker handle removed during ShutdownModule. */
	FTSTicker::FDelegateHandle ClientStatTickerHandle;

	/** FWorldDelegates::OnWorldCleanup handle (client-only), removed on ShutdownModule. */
	FDelegateHandle WorldCleanupHandle;

	/** Client-only map-load delegate handles, removed on ShutdownModule. */
	FDelegateHandle PreLoadMapHandle;
	FDelegateHandle PostLoadMapHandle;
};
