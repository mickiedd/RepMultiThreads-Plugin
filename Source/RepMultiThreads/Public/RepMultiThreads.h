// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"
#include "Containers/Ticker.h"

#if !UE_BUILD_SHIPPING
class FRepStatsWsServer;
#endif
class UWorld;

class FRepMultiThreadsModule : public IModuleInterface
{
public:
	/** IModuleInterface implementation */
	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

private:
#if !UE_BUILD_SHIPPING
	/** Publish dedicated server stats to the optional local WebSocket listener. */
	bool OnStatsTick(float DeltaTime);
#endif

	/** Maintain the client heartbeat and ping snapshot in every build. */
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

#if !UE_BUILD_SHIPPING
	TUniquePtr<FRepStatsWsServer> WsServer;
	TUniquePtr<FRepStatsWsServer> ClientWsServer;
	FTSTicker::FDelegateHandle StatTickerHandle;
#endif

	FTSTicker::FDelegateHandle ClientStatTickerHandle;

	/** FWorldDelegates::OnWorldCleanup handle (client-only), removed on ShutdownModule. */
	FDelegateHandle WorldCleanupHandle;

	/** Client-only map-load delegate handles, removed on ShutdownModule. */
	FDelegateHandle PreLoadMapHandle;
	FDelegateHandle PostLoadMapHandle;
};
