// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "GameNetDriver.h"

#include "Async/Async.h"
#include "Engine/ActorChannel.h"
#include "Engine/Level.h"
#include "Engine/LevelScriptActor.h"
#include "Engine/NetworkObjectList.h"
#include "Engine/PackageMapClient.h"
#include "Engine/World.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/WorldSettings.h"
#include "GameNetConnection.h"
#include "HAL/IConsoleManager.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "Net/Core/Connection/NetCloseResult.h"
#include "ProfilingDebugging/CpuProfilerTrace.h"
#include "RepUtils.h"
#include "Sockets.h"
#include "TsRepClientFlowControl.h"
#include "TsRepPrimaryIPv6.h"
#include "TsRepRouter.h"
#include "TsRepRPCArchive.h"
#include "TsRepThread.h"
#include "UObject/UObjectGlobals.h"

bool GTrackRedundantRemovalOps = false;
FAutoConsoleVariableRef CVarTrackRedundantRemovalOps(
	TEXT("tsrep.TrackRedundantRemovalOps"),
	GTrackRedundantRemovalOps,
	TEXT("If enabled, tracks and logs redundant RemovePlayerObjRelevancy operations across ticks.")
);

int32 GObjNotAckedGaveUpLimit = 5;
FAutoConsoleVariableRef CVarObjNotAckedGaveUpLimit(
	TEXT("tsrep.ObjNotAckedGaveUpLimit"),
	GObjNotAckedGaveUpLimit,
	TEXT("Number of retries after which the system will give up on an unacknowledged object and log a warning (default: 5).")
);

// Timeout (seconds) after which a GUID that has reached the give-up limit is released so TickReliable can
// rebuild a retry task, giving a transient stall (divided-packet reassembly, brief relevance gap, busy server
// tick) another chance. The give-up lock is otherwise permanent for the life of the connection: once Count
// reaches the limit we stop retrying, so the object never acks and the entry never clears — self-reinforcing.
// On expiry the entry is removed and the count resets, so the retry/give-up cycle restarts cleanly. Default
// 60s. 0 = lock forever (legacy behavior). See UGameNetDriver::TickReliable + FGaveUpNotAckedEntry::LockedSince.
float GObjNotAckedGaveUpTimeoutSeconds = 60.0f;
FAutoConsoleVariableRef CVarObjNotAckedGaveUpTimeoutSeconds(
	TEXT("tsrep.ObjNotAckedGaveUpTimeoutSeconds"),
	GObjNotAckedGaveUpTimeoutSeconds,
	TEXT("Seconds a GUID stays in the give-up state before being released for another retry cycle (default 60). ")
	TEXT("Breaks the self-reinforcing permanent lock where a transiently-unacked actor never gets retried. ")
	TEXT("0 = lock forever (legacy behavior).")
);

bool GIsTickReliableOnClientEnabled = true;
FAutoConsoleVariableRef CVarIsTickReliableOnClientEnabled(
	TEXT("tsrep.IsTickReliableOnClientEnabled"),
	GIsTickReliableOnClientEnabled,
	TEXT("Is enabled, will check if a Obj is acked or not, and then request the server to resend again if not acked.")
);

void UGameNetDriver::DetachWorkers()
{
	if (FTsRep::Cache().NetDriver == this)
	{
		// A replacement pending driver can take ownership before UE finishes destroying
		// the old one. Only the current owner may release the process-wide transport.
		FTsRepRunnable::DriverTickRate.Store(0);
		if (IsRunningDedicatedServer())
		{
			// The router consumes worker state and the workers can still enqueue data
			// while winding down. Keep the closed queue alive until all producers exit.
			FTsRepRouter::StopAndJoin();
		}
		FTsRep::Stop();
		if (IsRunningDedicatedServer())
		{
			FTsRepRouter::FinalizeShutdownForRestart();
		}
		FTsRep::Cache().NetDriver = nullptr;
		FTsRepRPCArchive::ClearFunctionListCache();
	}
	GaveUpNotAckedGuids.Empty();
}

void UGameNetDriver::BeginDestroy()
{
	DetachWorkers();
	Super::BeginDestroy();
}

void UGameNetDriver::LowLevelDestroy()
{
	DetachWorkers();
	Super::LowLevelDestroy();
}

void UGameNetDriver::ClearGaveUpNotAckedGuid(const FNetworkGUID& InGuid)
{
	GaveUpNotAckedGuids.Remove(InGuid);
}

void UGameNetDriver::OnLevelAddedToWorld(ULevel* Level, UWorld* InWorld)
{
	Super::OnLevelAddedToWorld(Level, InWorld);
	if (!Level) return;
	if (AWorldSettings* LevelWorldSettings = Level->GetWorldSettings())
	{
		FTsRepUtils::SaveAlwaysRelevancy(FTsRepUtils::GetUniqueID(LevelWorldSettings));
	}
	if (const ALevelScriptActor* LevelScript = Level->GetLevelScriptActor())
	{
		FTsRepUtils::SaveAlwaysRelevancy(FTsRepUtils::GetUniqueID(LevelScript));
	}
}

void UGameNetDriver::OnLevelRemovedFromWorld(ULevel* Level, UWorld* InWorld)
{
	Super::OnLevelRemovedFromWorld(Level, InWorld);
	if (!Level) return;
	if (const AWorldSettings* LevelWorldSettings = Level->GetWorldSettings())
	{
		FTsRepUtils::RemoveAlwaysRelevancy(FTsRepUtils::GetUniqueID(LevelWorldSettings));
	}
	if (const ALevelScriptActor* LevelScript = Level->GetLevelScriptActor())
	{
		FTsRepUtils::RemoveAlwaysRelevancy(FTsRepUtils::GetUniqueID(LevelScript));
	}
}

FUniqueSocket UGameNetDriver::CreateAndBindSocket(TSharedRef<FInternetAddr> BindAddr, int32 Port,
	bool bReuseAddressAndPort, int32 DesiredRecvSize, int32 DesiredSendSize, FString& Error)
{
	if (!TsRepPrimaryIPv6::ApplyMultihome(PrimaryMultihomeAddress, BindAddr, Error)) return nullptr;
	return Super::CreateAndBindSocket(BindAddr, Port, bReuseAddressAndPort, DesiredRecvSize, DesiredSendSize, Error);
}

bool UGameNetDriver::InitBase(bool bInitAsClient, FNetworkNotify* InNotify, const FURL& URL, bool bReuseAddressAndPort,
	FString& Error)
{
	if (!bInitAsClient && !IsRunningDedicatedServer())
	{
		Error = TEXT("RepMultiThreads requires a dedicated server. Start the server in its own process with -server.");
		return false;
	}
	if (IsUsingIrisReplication())
	{
		Error = TEXT("RepMultiThreads requires actor channels and NetGUIDs. Disable Iris for this net driver.");
		return false;
	}

	// An unconfigured subclass of IpNetDriver inherits IpConnection from BaseEngine.ini.
	// A standard IP connection cannot exchange the secondary transport credentials.
	if (NetConnectionClassName.IsEmpty() || NetConnectionClassName == TEXT("/Script/OnlineSubsystemUtils.IpConnection"))
	{
		NetConnectionClassName = UGameNetConnection::StaticClass()->GetPathName();
	}
	bRequireTsRepPrimaryIPv6 = FParse::Param(FCommandLine::Get(), TEXT("TsRepPrimaryIPv6"));
	PrimaryMultihomeAddress.Reset();
	FParse::Value(FCommandLine::Get(), TEXT("Multihome="), PrimaryMultihomeAddress);
	if (!TsRepPrimaryIPv6::PrepareStartup(bRequireTsRepPrimaryIPv6, bInitAsClient, PrimaryMultihomeAddress, Error))
	{
		UE_LOG(LogNet, Error, TEXT("%s"), *Error);
		return false;
	}
	// A primary bind failure must not start TsRep workers or reserve secondary/router ports.
	if (!Super::InitBase(bInitAsClient, InNotify, URL, bReuseAddressAndPort, Error)) return false;

	const auto FailStartup = [this, &Error](const FString& Reason)
	{
		Error = Reason;
		LowLevelDestroy();
		return false;
	};
	if (!NetConnectionClass || !NetConnectionClass->IsChildOf(UGameNetConnection::StaticClass()))
	{
		return FailStartup(TEXT("RepMultiThreads requires GameNetConnection or a subclass."));
	}
	if (!bInitAsClient)
	{
		FString Evidence;
		if (!TsRepPrimaryIPv6::ValidateListen(GetSocket(), PrimaryMultihomeAddress, bRequireTsRepPrimaryIPv6, Error, Evidence))
		{
			UE_LOG(LogNet, Error, TEXT("%s"), *Error);
			Super::LowLevelDestroy();
			return false;
		}
		UE_LOG(LogNet, Log, TEXT("TsRep.PrimaryListenReady %s primary_ipv6_required=%u secondary_bootstrap=not_started"),
			*Evidence, bRequireTsRepPrimaryIPv6 ? 1u : 0u);

		// The IP driver may bind a different port (auto-selection or a busy requested port).
		const int32 PrimaryPort = GetSocket()->GetPortNo();
		const int32 WorkerPort = PrimaryPort + TS_REP_SERVER_PORT_DELTA;
		const uint16 RouterPort = TS_REP_ROUTER_PORT;
		if (PrimaryPort <= 0 || WorkerPort > MAX_uint16 || PrimaryPort == RouterPort || WorkerPort == RouterPort)
		{
			return FailStartup(FString::Printf(TEXT("Invalid RepMultiThreads ports. Primary=%d Worker=%d Router=%u"),
				PrimaryPort, WorkerPort, RouterPort));
		}

		FTsRep::Cache().NetDriver = this;
		FTsRep::Cache().DSPort = PrimaryPort;
		FTsRep::Cache().ServerWatermark = FMath::RandRange(1, 255);
		for (ETsRepFunType Type : {ERepFun_Main, ERepFun_Variables, ERepFun_ObjPlayer_Tier1,
			ERepFun_ObjPlayer_Tier2, ERepFun_ObjPlayer_Tier3, ERepFun_ObjPlayer_TierMax, ERepFun_RPCs, ERepFun_Profile})
		{
			if (!FTsRep::Thread().Init(Type))
			{
				return FailStartup(FString::Printf(TEXT("Failed to start replication worker %d."), int32(Type)));
			}
		}
		if (!FTsRep::Thread()[ERepFun_Main]->InitServerSockets(WorkerPort, PrimaryPort))
		{
			return FailStartup(FString::Printf(TEXT("Cannot bind RepMultiThreads worker to port %d."), WorkerPort));
		}
		FTsRepRouterRunnable* Router = FTsRepRouter::GetTsRouterThread();
		if (Router && !Router->IsValid())
		{
			Router->SlaveInitRouterSocket(PrimaryPort, WorkerPort, FTsRep::Thread()[ERepFun_Main]);
		}
		if (!Router || !Router->IsValid())
		{
			return FailStartup(TEXT("Failed to initialize RepMultiThreads router socket."));
		}

		// Publish the tick rate only once every worker is available for cross-thread dispatch.
		const int32 TickRate = GetNetServerMaxTickRate();
		FTsRepRunnable::DriverTickRate.Store(TickRate > 0 ? TickRate : 30);
		UE_LOG(LogNet, Log, TEXT("RepMultiThreads server primary=%d worker=%d router=%u threads=%d"),
			PrimaryPort, WorkerPort, RouterPort, FTsRep::Thread().Num());
	}
	else
	{
		FTsRep::Cache().NetDriver = this;
		if (!FTsRep::Thread().Init(ERepFun_Main))
		{
			return FailStartup(TEXT("Failed to start client replication worker."));
		}
	}
	return true;
}

int32 UGameNetDriver::ServerReplicateActors(float DeltaSeconds)
{
	// Only the dedicated worker driver throttles the stock actor scan. Keep
	// connection flushes, ACKs and the secondary transport on their own clocks.
	if (!IsRunningDedicatedServer() || !FTsRep::IsValid() || FTsRep::Cache().NetDriver != this)
	{
		return Super::ServerReplicateActors(DeltaSeconds);
	}
	float PassDelta = 0.f;
	return NativeCadence.Advance(FPlatformTime::Seconds(), DeltaSeconds, PassDelta)
		? Super::ServerReplicateActors(PassDelta) : 0;
}

void UGameNetDriver::TickFlush(float DeltaSeconds)
{
	const uint64 PreviousPasses = GetNativeReplicationPasses();
	Super::TickFlush(DeltaSeconds);
	if (!GetWorld() || FTsRep::Cache().NetDriver != this || !FTsRep::IsValid())
	{
		return;
	}

	TRACE_CPUPROFILER_EVENT_SCOPE(TickFlush_TsRepObjProcessing);
	const bool bServer = IsRunningDedicatedServer();
	// A native scan may open channels. Finish registration and the channel
	// sync first on those frames. Otherwise overlap already queued RPCs
	// with property comparison, without publishing the property frame early.
	if (bServer && GetNativeReplicationPasses() == PreviousPasses)
	{
		FTsRepRunnable::PublishServerRPCs();
	}
	if (!bServer)
	{
		FTsRep::Cache().GFrameCounter.Store(GFrameCounter);
		if (LastNetGUIDAckTime == 0.0)
		{
			LastNetGUIDAckTime = FPlatformTime::Seconds();
		}
	}

	for (FTsRepObjectIterator It; It; ++It)
	{
		ITsRepExecObject* Obj = *It;
		UObject* Object = Cast<UObject>(Obj);
		if (!IsValid(Object) || Object->GetWorld() != GetWorld() || !Obj->IsReplicated())
		{
			continue;
		}
		if (!bServer)
		{
			TickReliable(Obj);
			continue;
		}

		// The stock replication pass assigned NetGUIDs. Register each owner once, together
		// with all its components, before notifying any worker of its active connections.
		if (!Obj->IsRegisterFinish())
		{
			AActor* Actor = Cast<AActor>(Object);
			if (Actor && GuidCache.IsValid() && GuidCache->GetNetGUID(Actor).IsValid())
			{
				FTsRep::Instance().RegisterActor(this, Actor);
			}
		}
		if (GIsTickCompareEnabled)
		{
			Obj->TickCompare();
		}
	}
	if (bServer && GetNativeReplicationPasses() != PreviousPasses)
	{
		// Reconcile the channel set immediately after the native pass. Worker
		// property comparison above and callback delivery below run every tick.
		SyncActorChannels();
	}
	FTsRep::Task().Tick();
	if (bServer)
	{
		FTsRepRunnable::PublishServerFrame(GFrameCounter);
	}
}

void UGameNetDriver::SyncActorChannels()
{
	TRACE_CPUPROFILER_EVENT_SCOPE(RepMultiThreads_SyncActorChannels);
	// Follow the engine's actual per-connection decisions, including owner-only actors,
	// level visibility, dormancy and saturation. Keep only scalar IDs outside the game thread.
	for (UNetConnection* NetConnection : ClientConnections)
	{
		UGameNetConnection* Connection = Cast<UGameNetConnection>(NetConnection);
		if (Connection && Connection->LocalPlayerId && Connection->GetConnectionState() == USOCK_Open)
		{
			Connection->SyncActorRelevancy();
		}
	}

	// Workers can request an immediate repair after an irregular-distance update. A late
	// request must never restore a pair whose primary actor channel has since closed.
	TPair<OBJECT_UNIQUE_TYPE, PLAYER_UNIQUE_TYPE> Pair;
	while (FTsRep::Cache().IrregularDistancePendingResendQueue.Dequeue(Pair))
	{
		uint64 NetGUID = 0;
		AActor* Actor = FTsRep::Cache().ObjNetGUIDList.Find(Pair.Key, NetGUID)
			? Cast<AActor>(GetObject(NetGUID)) : nullptr;
		for (UNetConnection* NetConnection : ClientConnections)
		{
			UGameNetConnection* Connection = Cast<UGameNetConnection>(NetConnection);
			if (!Connection || Connection->LocalPlayerId != Pair.Value)
			{
				continue;
			}
			if (Actor && Connection->FindActorChannelRef(Actor) && FTsRepUtils::IsNetRelevantFor(Actor, Pair.Value))
			{
				FTsRep::Instance().SavePlayerActorRelevancy(Pair.Value, Actor, false);
			}
			else
			{
				FTsRep::Instance().RemovePlayerObjRelevancy(Pair.Value, Pair.Key);
			}
			break;
		}
	}
}

void UGameNetDriver::TickReliable(ITsRepExecObject* InObj)
{
	if (!GIsTickReliableOnClientEnabled) return;

	if (GuidCache.IsValid() && InObj->GetTsRepArchive() && InObj->GetTsRepArchive()->IsValid())
	{
		UObject* Object = Cast<UObject>(InObj);
		if (Object == nullptr || !IsValid(Object))
		{
			return;
		}

		// Verify the object belongs to the same world as this NetDriver
		if (Object->GetWorld() != GetWorld())
		{
			return;
		}

		auto ActorGUID = GuidCache->GetNetGUID(Object);

		// Check if the object can be supported by the GuidCache (avoid cross-instance issues)
		if (!GuidCache->SupportsObject(Object))
		{
			return;
		}

		if (ActorGUID.IsValid())
		{
			if (FTsRep::Cache().IsObjAcked(ActorGUID))
			{
// Once the GUID is acknowledged, clear the abandoned state so a reused or recovered
// GUID is not blocked by an old failure.
				GaveUpNotAckedGuids.Remove(ActorGUID);
				// A live ack: the server is hearing us, so reset the incompatible-server (send-direction)
				// kick watchdog and refresh the ack clock. On a healthy connection this runs constantly
				// (the local player's own actors ack every frame), so give-up events for irrelevant/
				// distant actors never accumulate to the threshold.
				NotAckedKickState.Reset();
				LastNetGUIDAckTime = FPlatformTime::Seconds();
				return;
			}
			double DistanceToSelf = 0;
			AActor* Actor = Cast<AActor>(Object);
			Actor = Actor ? Actor : Cast<AActor>(Object->GetOuter());
			if (Actor && GetWorld() && GetWorld()->GetFirstPlayerController())
			{
				if (auto Self = GetWorld()->GetFirstPlayerController()->GetPawn())
				{
					DistanceToSelf = FVector::Dist(Actor->GetActorLocation(), Self->GetActorLocation());
				}
			}
// This GUID has reached its retry limit. Abandon it and do not create another task.
			if (const FGaveUpNotAckedEntry* GaveUpEntry = GaveUpNotAckedGuids.Find(ActorGUID);
				GaveUpEntry && GaveUpEntry->Count >= GObjNotAckedGaveUpLimit)
			{
				// Time-bound the give-up lock. Once the limit is reached we normally stop retrying (for
				// fully-synced objects) forever, which is self-reinforcing: no retry -> the object never
				// acks -> the entry never clears. After the timeout, release the entry so TickReliable
				// falls through and rebuilds a fresh retry task, giving a transient stall another chance.
				// 0 = legacy permanent lock.
				const double Now = FPlatformTime::Seconds();
				const bool bLockExpired = GObjNotAckedGaveUpTimeoutSeconds > 0.0f
					&& GaveUpEntry->LockedSince > 0.0
					&& (Now - GaveUpEntry->LockedSince) >= (double)GObjNotAckedGaveUpTimeoutSeconds;

				if (bLockExpired)
				{
					GaveUpNotAckedGuids.Remove(ActorGUID);
					UE_LOG(LogTsRepThread, Verbose, TEXT("%s GUID <%s> give-up lock expired after %.1fs, re-arming retry."),
						ANSI_TO_TCHAR(__FUNCTION__), *ActorGUID.ToString(), (double)GObjNotAckedGaveUpTimeoutSeconds);
					// Fall through to rebuild a retry task below.
				}
				else
				{
					bool bIsSelfObjOwner = Actor ? Actor->GetLocalRole() == ENetRole::ROLE_AutonomousProxy : false;
					if (auto ObjTsRepArchive = InObj->GetTsRepArchive();
						ObjTsRepArchive && ObjTsRepArchive->HasAllReliableSync(bIsSelfObjOwner))
					{
						// If it's finish synced, stop asking for Acked.
						UE_LOG(LogTsRepThread, Warning, TEXT("%s Actor %s with GUID <%s> has reached gave up limit for not being acked, skipping reliable bunch. Distance to Self: %.2fm"),
							ANSI_TO_TCHAR(__FUNCTION__), *Object->GetName(), *ActorGUID.ToString(), DistanceToSelf / 100.f);
						return;
					}
				}
			}

			if (InObj->GetTsRepArchive()->CachingConditionalTaskID > 0 &&
				FTsRep::Task().IsTaskRunning(InObj->GetTsRepArchive()->CachingConditionalTaskID))
			{
				return;
			}

			TWeakObjectPtr<UGameNetDriver> WeakDriver(this);
			// Retry budget for the "obj NetGUID not yet acked" wait: poll every tick, give up after
			// 5 seconds of wall-clock time (FPS-independent). Named so the give-up log below
			// reports the real budget directly.
			constexpr float ObjNotAckedRetrySeconds = 5.f;
			InObj->GetTsRepArchive()->CachingConditionalTaskID = FTsRep::Task().AddConditionTask([ActorGUID]()
				{
					return FTsRep::Cache().IsObjAcked(ActorGUID);
				},
				[ActorGUID, WeakDriver]() {
// The condition succeeded, so clear the abandoned state and do not let an old count
// block future work.
					if (WeakDriver.IsValid())
					{
						WeakDriver->ClearGaveUpNotAckedGuid(ActorGUID);
					}
				},
				[ActorGUID, WeakDriver, DistanceToSelf, ObjNotAckedRetrySeconds]()
				{
					if (!WeakDriver.IsValid())
					{
						return;
					}

// The retry limit was reached without a server response. Record the GUID as abandoned
// so later processing cannot recreate tasks forever.
					UGameNetDriver* Driver = WeakDriver.Get();
					FGaveUpNotAckedEntry& Entry = Driver->GaveUpNotAckedGuids.FindOrAdd(ActorGUID);
					++Entry.Count;
					// Stamp the moment the lock first takes effect (Count reaches the limit); the TickReliable
					// scan uses this to expire the lock after tsrep.ObjNotAckedGaveUpTimeoutSeconds and re-arm retry.
					if (Entry.Count >= GObjNotAckedGaveUpLimit && Entry.LockedSince == 0.0)
					{
						Entry.LockedSince = FPlatformTime::Seconds();
					}

					if (FTsRep::Thread()[ERepFun_Main]->ClientSendMessage(
						Msg_NetGUIDNotAck,
						FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
						0,
						ActorGUID
					) > 0)
					{
						UE_LOG(LogTsRepThread, Warning, TEXT("%s Unreliable BunchPacket for Obj %s Not Acked after %.1fs, giving up. Distance to Self: %.2fm"),
							ANSI_TO_TCHAR(__FUNCTION__), *ActorGUID.ToString(), ObjNotAckedRetrySeconds, DistanceToSelf / 100.f);
					}

					// Incompatible-server kick watchdog (send direction). This give-up means the server
					// never acked this client reliable bunch for the whole retry window — but a give-up
					// ALONE does not prove the server is incompatible. All the gating logic lives in
					// TsRepNotAckedKick::Evaluate (unit-tested, no engine deps); everything this block does
					// is gather the inputs and act on the verdict. See that header for why each gate exists.
					//
					// The input that matters most here is bClientNotReady. Right after a travel the client
					// spawns ~90 actors in one frame and obj-data cannot apply until each has BegunPlay, so
					// NOTHING acks for several seconds — through no fault of the server. Feeding that state
					// in is what stops the post-travel storm from being read as an incompatible server.
					const double Now = FPlatformTime::Seconds();
					TsRepNotAckedKick::FConfig KickConfig;
					KickConfig.Threshold = GTsRepNotAckedKickThreshold;
					KickConfig.StallSeconds = GTsRepNotAckedKickStallSeconds;
					KickConfig.MaxDistanceMeters = GTsRepNotAckedKickMaxDistance;
					KickConfig.SampleWindowSeconds = GTsRepNotAckedKickSampleWindowSeconds;
					KickConfig.MinStreakSeconds = GTsRepNotAckedKickMinStreakSeconds;

					TsRepNotAckedKick::FInput KickInput;
					KickInput.NowSeconds = Now;
					KickInput.LastAckSeconds = Driver->LastNetGUIDAckTime;
					KickInput.DistanceToSelfCm = DistanceToSelf;
					// Post-travel grace (actors still spawning, GuidCache rebuilding) or the engine still
					// streaming in the assets a pending spawn is gated behind. Either way the client, not
					// the server, is why acks have stopped.
					KickInput.bClientNotReady = FTsRep::Cache().IsWithinClientWorldResetGrace()
						|| ::IsLoading() || ::GetNumAsyncPackages() > 0;
					KickInput.bKickAlreadySent = Driver->bIncompatibleServerKickSent
						|| FTsRepUtils::IsIncompatibleServerKickSent();

					const TsRepNotAckedKick::EAction KickAction =
						TsRepNotAckedKick::Evaluate(KickConfig, KickInput, Driver->NotAckedKickState);
					if (KickAction == TsRepNotAckedKick::EAction::Kick)
					{
						FTsRepRunnable* ExpectedMainRunnable = FTsRep::IsValid()
							? FTsRep::Thread()[ERepFun_Main]
							: nullptr;
						if (ExpectedMainRunnable && !ExpectedMainRunnable->bPlayingReplay)
						{
							const uint32 ExpectedClientSessionGeneration =
								ExpectedMainRunnable->GetClientSessionGeneration();
							UE_LOG(LogTsRepThread, Error,
							TEXT("%s %u unacked give-up samples over %.1fs (no ack on player's own actors for >%.1fs, ")
							TEXT("client not mid-travel/loading) — the server is not acknowledging this client (likely ")
							TEXT("an old server that can't parse its wire format). Returning player to login."),
							ANSI_TO_TCHAR(__FUNCTION__),
							Driver->NotAckedKickState.SampleCount,
							TsRepNotAckedKick::GetStreakSeconds(Driver->NotAckedKickState, Now),
							GTsRepNotAckedKickStallSeconds);
							AsyncTask(ENamedThreads::GameThread,
								[WeakDriver, ExpectedMainRunnable, ExpectedClientSessionGeneration]()
							{
								if (!WeakDriver.IsValid() || !FTsRep::IsValid())
								{
									return;
								}
								FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
								if (!MainRunnable || MainRunnable != ExpectedMainRunnable ||
									MainRunnable->bPlayingReplay ||
									!MainRunnable->TryCommitIncompatibleServerKick(
										ExpectedClientSessionGeneration))
								{
									return;
								}
								WeakDriver->bIncompatibleServerKickSent = true;
								// TryCommit has released the endpoint mutex before the logout delegate runs.
								FTsRepUtils::ExecToGameInstance(
									TEXT("ClientReturnToMainMenu IncompatibleServer"));
							});
						}
					}
					else if (KickAction == TsRepNotAckedKick::EAction::Accumulate)
					{
						// Log only counted samples (at most one per sample window), never the raw burst —
						// the old code path could emit hundreds of these in a single tick.
						UE_LOG(LogTsRepThread, Warning,
							TEXT("%s Unacked give-up sample %u/%d over %.1fs (need >=%.1fs) — watching for an ")
							TEXT("incompatible server."),
							ANSI_TO_TCHAR(__FUNCTION__),
							Driver->NotAckedKickState.SampleCount,
							GTsRepNotAckedKickThreshold,
							TsRepNotAckedKick::GetStreakSeconds(Driver->NotAckedKickState, Now),
							GTsRepNotAckedKickMinStreakSeconds);
					}
				}
#if !UE_BUILD_SHIPPING
				, FString::Printf(TEXT("TsRep_ReliableObjNotAcked_%s"), *Object->GetName())
#endif
				, ObjNotAckedRetrySeconds)->TaskID;
		}
	}
}

bool UGameNetDriver::CloseConnectionForPlayer(const uint64 InPlayerUniqueId, const uint64 ExpectedPrimarySessionToken, const FString& InReason)
{
	check(IsInGameThread());
	if (ExpectedPrimarySessionToken == 0) return false;
	for (UNetConnection* Connection : ClientConnections)
	{
		UGameNetConnection* GameConnection = Cast<UGameNetConnection>(Connection);
		if (!GameConnection || GameConnection->LocalPlayerId != InPlayerUniqueId ||
			!TsRepClientFlowControl::IsKickSessionCurrent(ExpectedPrimarySessionToken, GameConnection->TsRepPrimarySessionToken) ||
			GameConnection->GetConnectionState() == USOCK_Closed)
		{
			continue;
		}

		GameConnection->RecordDisconnectIntent(InReason, TEXT("UGameNetDriver::CloseConnectionForPlayer"), false);
		UE_LOG(LogNet, Error,
			TEXT("[DisconnectTrace] Phase=ReliableStreamGapKick Side=Server Player=%llu Reason='%s' State=%s Remote='%s' Driver='%s' PC='%s'"),
			InPlayerUniqueId, *InReason, LexToString(GameConnection->GetConnectionState()),
			GameConnection->GetRemoteAddr().IsValid() ? *GameConnection->GetRemoteAddr()->ToString(true) : TEXT("None"),
			*GetName(), GameConnection->PlayerController ? *GameConnection->PlayerController->GetName() : TEXT("None"));
		GameConnection->Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, InReason));
		return true;
	}
	return false;
}

UObject* UGameNetDriver::GetObject(uint64 InNetGUIDValue) const
{
	FNetworkGUID NetGUID;
	NetGUID.ObjectId = InNetGUIDValue;
	const FNetGuidCacheObject* Entry = GuidCache.IsValid() ? GuidCache->GetCacheObject(NetGUID) : nullptr;
	return Entry ? Entry->Object.Get() : nullptr;
}

int32 UGameNetDriver::GetNetworkObjectsCount() const
{
	return GetNetworkObjectList().GetAllObjects().Num();
}

int32 UGameNetDriver::GetActiveObjectsCount() const
{
	return GetNetworkObjectList().GetActiveObjects().Num();
}

bool UGameNetDriver::HasGivenUpNotAcked(const FNetworkGUID& InNetGUID) const
{
	return InNetGUID.IsValid() && GaveUpNotAckedGuids.Contains(InNetGUID);
}

UGameNetDriver::FGaveUpNotAckedInfo UGameNetDriver::GetGiveUpNotAckedInfo(const FNetworkGUID& InNetGUID) const
{
	FGaveUpNotAckedInfo Info;
	if (!InNetGUID.IsValid())
	{
		return Info;
	}
	if (const FGaveUpNotAckedEntry* Entry = GaveUpNotAckedGuids.Find(InNetGUID))
	{
		Info.bPresent = true;
		Info.Count = Entry->Count;
		Info.bLimitReached = Entry->Count >= GObjNotAckedGaveUpLimit;
		// LockedSince is only stamped once Count reaches the limit; -1 means "recorded but retries not yet
		// stopped". A SecondsLocked that keeps growing past tsrep.ObjNotAckedGaveUpTimeoutSeconds without the
		// entry clearing means TickReliable's re-arm never ran for this GUID (mechanism stall).
		if (Entry->LockedSince > 0.0)
		{
			Info.SecondsLocked = FPlatformTime::Seconds() - Entry->LockedSince;
		}
	}
	return Info;
}
