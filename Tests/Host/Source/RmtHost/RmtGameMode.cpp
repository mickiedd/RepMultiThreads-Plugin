#include "RmtGameMode.h"

#include "Async/Async.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/SpectatorPawn.h"
#include "GameNetConnection.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTLS.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "TsRepProtocal.h"

namespace
{
constexpr int32 ClientCount = 2;
constexpr int32 LastRound = 6;
constexpr uint64 StampBase = 0x123456789ABCDEF0ull; // Above the exact integer range of double.

FString LabelFor(int32 Round)
{
	// Exercise Unicode strings, non-empty to empty transitions, and reassigning after a reset.
	return Round % 3 == 0 ? FString() : FString::Printf(TEXT("Round \u03a9 %d"), Round);
}

const FString& StopFile()
{
	static const FString Path = []
	{
		FString Result;
		FParse::Value(FCommandLine::Get(), TEXT("RmtSmokeStopFile="), Result);
		return Result;
	}();
	return Path;
}

void CheckStopFile()
{
	if (IFileManager::Get().FileExists(*StopFile()))
	{
		FPlatformMisc::RequestExit(false);
	}
}

bool VerifyWorkers()
{
	TSet<uint32> WorkerIds;
	const uint32 GameThread = FPlatformTLS::GetCurrentThreadId();
	for (const ETsRepFunType Type : {ERepFun_Main, ERepFun_Variables, ERepFun_RPCs, ERepFun_Profile,
		ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_Tier2, ERepFun_ObjPlayer_Tier3, ERepFun_ObjPlayer_TierMax})
	{
		const FTsRepRunnable* Worker = FTsRep::Thread()[Type];
		const uint32 Id = Worker ? Worker->GetWorkerThreadId() : 0;
		if (!Id || Id == GameThread || WorkerIds.Contains(Id) || !Worker->IsRunning())
		{
			UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Invalid worker type=%d id=%u game=%u"), int32(Type), Id, GameThread);
			return false;
		}
		WorkerIds.Add(Id);
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_WORKER type=%s id=%u game=%u"), *Worker->ThreadName, Id, GameThread);
	}
	return true;
}
}

ARmtProbe::ARmtProbe(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bReplicates = true;
	bAlwaysRelevant = true;
}

void ARmtProbe::PostActorCreated()
{
	// Declare the schema before ATsActorBase registers this instance on either peer.
	REGISTER_ASYNC_PUBLIC_PROPERTY(Sequence);
	REGISTER_ASYNC_PUBLIC_PROPERTY_NO_COMPARE(Stamp);
	REGISTER_ASYNC_PUBLIC_PROPERTY(bEnabled);
	REGISTER_ASYNC_PUBLIC_PROPERTY(Label);
	REGISTER_ASYNC_PUBLIC_PROPERTY(Code);
	REGISTER_ASYNC_PRIVATE_PROPERTY(OwnerValue);
	REGISTER_ASYNC_SIMULATED_PROPERTY(ObserverValue);
	Super::PostActorCreated();
}

void ARmtProbe::Advance()
{
	++Sequence;
	Stamp = StampBase + Sequence;
	bEnabled = Sequence % 2 == 0; // First snapshot intentionally matches the constructor default.
	Label = LabelFor(Sequence);
	Code = uint16(60000 + Sequence);
	OwnerValue = 100 + Sequence;
	ObserverValue = 200 + Sequence;
	if (Sequence > 1)
	{
		// Initial state arrives from the plugin's first snapshot. Later rounds
		// require both automatic comparison and an explicit no-compare push.
		PUSH_ASYNC_PROPERTY(this, Stamp);
		RPC_THREE_PARAMS(this, AnnounceRound, Sequence, Stamp, Label);
	}
	UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_PUBLISH round=%d stamp=%llu"), Sequence, Stamp);
}

void ARmtProbe::Confirm()
{
	RPC_ZERO_PARAMS(this, Finish);
}

void ARmtProbe::Finish_Implementation()
{
	check(IsInGameThread());
	bConfirmed = true;
}

void ARmtProbe::AnnounceRound_Implementation(int32 Round, uint64 RoundStamp, const FString& RoundLabel)
{
	check(IsInGameThread());
	if (!HasAuthority())
	{
		if (Round != AnnouncedRound + 1 || RoundStamp != StampBase + Round || RoundLabel != LabelFor(Round))
		{
			UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Multicast expected=%d received=%d stamp=%llu label='%s'"),
				AnnouncedRound + 1, Round, RoundStamp, *RoundLabel);
		}
		AnnouncedRound = Round;
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_MULTICAST round=%d"), Round);
	}
}

bool ARmtProbe::Received(int32 Round, bool bOwner) const
{
	return !HasAuthority() && Sequence == Round && Stamp == StampBase + Round &&
		bEnabled == (Round % 2 == 0) && Label == LabelFor(Round) && Code == 60000 + Round &&
		OwnerValue == (bOwner ? 100 + Round : 0) && ObserverValue == (bOwner ? 0 : 200 + Round) &&
		AnnouncedRound == Round;
}

bool ARmtProbe::CheckNotifications(int32 Round, bool bOwner) const
{
	if (SequenceCount != Round || StampCount != Round || EnabledCount != Round || LabelCount != Round ||
		CodeCount != Round || OwnerCount != (bOwner ? Round : 0) || ObserverCount != (bOwner ? 0 : Round))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Notifications round=%d owner=%d sequence=%d stamp=%d enabled=%d label=%d code=%d private=%d simulated=%d"),
			Round, bOwner, SequenceCount, StampCount, EnabledCount, LabelCount, CodeCount, OwnerCount, ObserverCount);
		return false;
	}
	return true;
}

void ARmtController::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (StopFile().IsEmpty() || HasAuthority() || !IsLocalController()) return;
	CheckStopFile();
	if (NextRound > LastRound + 1 || !FTsRep::IsValid()) return;

	const FTsRepRunnable* Receiver = FTsRep::Thread()[ERepFun_Main];
	const uint64 Wire = Receiver ? Receiver->GetActiveWireSessionId() : 0;
	if (!Wire) return;
	const uint32 WorkerId = Receiver->GetWorkerThreadId();
	if (!Receiver->IsRunning() || !WorkerId || WorkerId == FPlatformTLS::GetCurrentThreadId())
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Invalid client receiver id=%u"), WorkerId);
		return;
	}

	for (TActorIterator<ARmtProbe> It(GetWorld()); It; ++It)
	{
		const bool bOwner = It->GetOwner() == this;
		if (NextRound > LastRound)
		{
			// Recheck after the server received both final reports to catch late duplicate deliveries.
			if (!It->IsConfirmed()) return;
			if (It->Received(LastRound, bOwner) && It->CheckNotifications(LastRound, bOwner))
			{
				UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_CLIENT_PASS rounds=%d wire=%llu worker=%u owner=%d"),
					LastRound, Wire, WorkerId, bOwner);
			}
			else
			{
				UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Final state changed after acknowledgement"));
			}
			++NextRound;
			return;
		}
		if (!It->Received(NextRound, bOwner)) continue;
		if (!It->CheckNotifications(NextRound, bOwner)) return;
		const uint64 Observed = It->Stamp;
		const uint64 Visible = bOwner ? It->OwnerValue : It->ObserverValue;
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_RECEIVED round=%d stamp=%llu wire=%llu enabled=%d label='%s' code=%u owner=%d visible=%llu"),
			NextRound, Observed, Wire, It->bEnabled, *It->Label, uint32(It->Code), bOwner, Visible);
		RPC_THREE_PARAMS(this, ReportRound, Wire, Observed, Visible);
		++NextRound;
		break;
	}
}

void ARmtController::ReportRound_Implementation(uint64 WireSession, uint64 ReceivedStamp, uint64 VisibleValue)
{
	check(IsInGameThread());
	if (ARmtGameMode* Mode = GetWorld()->GetAuthGameMode<ARmtGameMode>())
	{
		Mode->ReceiveReport(this, WireSession, ReceivedStamp, VisibleValue);
	}
}

ARmtGameMode::ARmtGameMode()
{
	if (!StopFile().IsEmpty())
	{
		PlayerControllerClass = ARmtController::StaticClass();
		DefaultPawnClass = ASpectatorPawn::StaticClass();
		PrimaryActorTick.bCanEverTick = true;
	}
}

void ARmtGameMode::BeginPlay()
{
	Super::BeginPlay();
	if (StopFile().IsEmpty() || !IsRunningDedicatedServer()) return;
	if (!Cast<UGameNetDriver>(GetWorld()->GetNetDriver()) || !FTsRep::IsValid() || !VerifyWorkers())
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Replication driver or workers unavailable"));
		return;
	}
	UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_SERVER_READY workers=%d"), FTsRep::Thread().Num());
}

void ARmtGameMode::PostLogin(APlayerController* NewPlayer)
{
	Super::PostLogin(NewPlayer);
	if (StopFile().IsEmpty() || !IsRunningDedicatedServer() || Probe) return;
	FActorSpawnParameters Params;
	Params.Owner = NewPlayer;
	Probe = GetWorld()->SpawnActor<ARmtProbe>(Params);
	if (!Probe)
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Could not spawn probe"));
		return;
	}
	Probe->Advance();
}

void ARmtGameMode::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!StopFile().IsEmpty()) CheckStopFile();
}

void ARmtGameMode::ReceiveReport(ARmtController* Controller, uint64 WireSession, uint64 ReceivedStamp, uint64 VisibleValue)
{
	const UGameNetConnection* Connection = Cast<UGameNetConnection>(Controller->GetNetConnection());
	const uint64 Player = Connection ? Connection->LocalPlayerId : 0;
	FTsRepEndpointLifecycleState Route;
	if (!Probe || !Player || !WireSession || ReceivedStamp != Probe->Stamp ||
		VisibleValue != uint64(Probe->GetOwner() == Controller ? Probe->OwnerValue : Probe->ObserverValue) ||
		!FTsRep::Cache().GetEndpointLifecycleState(Player, Route) || !Route.bRouteActive ||
		Route.PrimarySessionToken != Connection->TsRepPrimarySessionToken || Route.WireSessionId != WireSession ||
		ReportedThisRound.Contains(Player) || (Probe->Sequence > 1 && WireByPlayer.FindRef(Player) != WireSession))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Invalid report player=%llu wire=%llu stamp=%llu"), Player, WireSession, ReceivedStamp);
		return;
	}
	WireByPlayer.Add(Player, WireSession);
	ReportedThisRound.Add(Player);
	UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_REPORT player=%llu wire=%llu round=%d"), Player, WireSession, Probe->Sequence);
	if (ReportedThisRound.Num() != ClientCount) return;

	if (Probe->Sequence == LastRound)
	{
		Probe->Confirm();
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_SERVER_PASS clients=%d rounds=%d"), ClientCount, LastRound);
		return;
	}
	ReportedThisRound.Reset();
	Probe->Advance();
}
