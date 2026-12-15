// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "RmtGameMode.h"

#include "HAL/PlatformTime.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/GameSession.h"
#include "GameFramework/SpectatorPawn.h"
#include "GameNetConnection.h"
#include "GameNetDriver.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformMisc.h"
#include "HAL/PlatformTLS.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "TsRepProtocal.h"

namespace
{
int32 ClientCount()
{
	static const int32 Count = []
	{
		int32 Value = 5;
		FParse::Value(FCommandLine::Get(), TEXT("RmtClientCount="), Value);
		return Value;
	}();
	return Count;
}

constexpr int32 LastRound = 6;
constexpr int32 MaxSmokeClients = 60;
constexpr int32 ImmediateProbeCount = 20;
constexpr int32 ProbeBatchSize = 8;
// Keep the unreliable pulse check below a full 60-way fanout burst.
// The benchmark has its own independent real-time scheduler.
constexpr int32 MaxProbeRecipientsPerBatch = 240;
constexpr int32 CodeBase = 59000;
static_assert(CodeBase + MaxSmokeClients * 100 + LastRound <= MAX_uint16);
constexpr uint64 StampBase = 0x123456789ABCDEF0ull; // Above the exact integer range of double.

uint64 StampFor(int32 Slot, int32 Round)
{
	return StampBase + uint64(Slot) * 100 + Round;
}

FString LabelFor(int32 Slot, int32 Round)
{
	// Exercise Unicode strings, non-empty to empty transitions, and reassigning after a reset.
	return Round % 3 == 0 ? FString() : FString::Printf(TEXT("Slot %d round \u03a9 %d"), Slot, Round);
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

const FString& ReconnectURL()
{
	static const FString URL = []
	{
		FString Value;
		FParse::Value(FCommandLine::Get(), TEXT("RmtReconnectURL="), Value);
		return Value;
	}();
	return URL;
}

void RegisterVariables()
{
	FTsRep::AddNetTypeGlobal(TEXT("GlobalRound"), NS_Number, Reliable_All);
	FTsRep::AddNetTypePrivate(TEXT("PersonalRound"), NS_Number, Reliable_All);
}

void CheckStopFile()
{
	// Keep filesystem work independent of the frame rate on uncapped peers.
	static double NextCheck = 0.0;
	const double Now = FPlatformTime::Seconds();
	if (Now < NextCheck) return;
	NextCheck = Now + 0.1;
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

bool URmtGameInstance::ExecuteDelegate(const FString& Key, void* Value, ETsNetSerializationParamType Type, int32 DataSize)
{
	check(IsInGameThread());
	const bool bPersonal = Key == TEXT("PersonalRound");
	if (!bPersonal && Key != TEXT("GlobalRound")) return Super::ExecuteDelegate(Key, Value, Type, DataSize);
	if (Type != NS_Number || !Value || !LocalSlot)
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Invalid variable %s"), *Key);
		return false;
	}
	const double Number = *static_cast<const double*>(Value);
	const int32 Offset = bPersonal ? 100 * LocalSlot : 0;
	int32& Current = bPersonal ? PersonalRound : GlobalRound;
	// A reliable retransmission may repeat the current value until its receipt is acknowledged.
	if (Number == Offset + Current) return true;
	if (Number != Offset + Current + 1 || Current == LastRound)
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Variable %s slot=%d expected=%d received=%f"), *Key, LocalSlot, Offset + Current + 1, Number);
		return false;
	}
	++Current;
	UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_VARIABLE key=%s slot=%d round=%d"), *Key, LocalSlot, Current);
	return true;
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
	REGISTER_ASYNC_PUBLIC_PROPERTY(Slot);
	REGISTER_ASYNC_NOTREPLICATE_PROPERTY(ServerOnly);
	REGISTER_ASYNC_PUBLIC_PROPERTY(Sequence);
	REGISTER_ASYNC_PUBLIC_PROPERTY_NO_COMPARE(Stamp);
	REGISTER_ASYNC_PUBLIC_PROPERTY(bEnabled);
	REGISTER_ASYNC_PUBLIC_PROPERTY(Label);
	REGISTER_ASYNC_PUBLIC_PROPERTY(PackedState);
	REGISTER_ASYNC_PUBLIC_PROPERTY(Code);
	REGISTER_ASYNC_PRIVATE_PROPERTY(OwnerValue);
	REGISTER_ASYNC_SIMULATED_PROPERTY(ObserverValue);
	Super::PostActorCreated();
}

void ARmtProbe::Advance()
{
	++Sequence;
	Stamp = StampFor(Slot, Sequence);
	ServerOnly = Slot * 100 + Sequence;
	bEnabled = Sequence % 2 == 0; // First snapshot intentionally matches the constructor default.
	Label = LabelFor(Slot, Sequence);
	PackedState.Value = bEnabled ? 0 : uint16(Slot * 100 + Sequence);
	PackedState.Tag = bEnabled ? 0 : uint8(Sequence);
	Code = uint16(CodeBase + ServerOnly);
	OwnerValue = 10000 + ServerOnly;
	ObserverValue = 20000 + ServerOnly;
	if (Sequence > 1)
	{
		// Initial state arrives from the plugin's first snapshot. Later rounds
		// require both automatic comparison and an explicit no-compare push.
		PUSH_ASYNC_PROPERTY(this, Stamp);
		PRIVATE_SET_VALUE(PersonalRound, Number, ServerOnly);
		RPC_THREE_PARAMS(this, AnnounceRound, Sequence, Stamp, Label);
		RPC_ONE_PARAMS(this, OwnerRound, Stamp);
		RPC_ONE_PARAMS_SKIPOWNER(this, ObserverRound, Stamp);
		RPC_ONE_PARAMS(this, Pulse, Stamp);
	}
	UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_PUBLISH slot=%d round=%d stamp=%llu"), Slot, Sequence, Stamp);
}

void ARmtProbe::Confirm()
{
	RPC_ZERO_PARAMS(this, Finish);
}

void ARmtProbe::Finish_Implementation()
{
	check(IsInGameThread());
	if (bConfirmed) UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Duplicate Finish slot=%d"), Slot);
	bConfirmed = true;
}

void ARmtProbe::RecordRpc(const TCHAR* Name, uint64 RoundStamp, int32& LastReceived)
{
	check(IsInGameThread());
	if (RoundStamp != StampFor(Slot, LastReceived + 1) || LastReceived >= LastRound)
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL %s slot=%d expectedRound=%d stamp=%llu"), Name, Slot, LastReceived + 1, RoundStamp);
		return;
	}
	++LastReceived;
	UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_RPC kind=%s slot=%d round=%d"), Name, Slot, LastReceived);
}

void ARmtProbe::AnnounceRound_Implementation(int32 Round, uint64 RoundStamp, const FString& RoundLabel)
{
	if (HasAuthority()) return;
	RecordRpc(TEXT("multicast"), RoundStamp, AnnouncedRound);
	if (Round != AnnouncedRound || RoundLabel != LabelFor(Slot, Round))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Multicast slot=%d round=%d label='%s'"), Slot, Round, *RoundLabel);
	}
}

void ARmtProbe::OwnerRound_Implementation(uint64 RoundStamp)
{
	RecordRpc(TEXT("owner"), RoundStamp, OwnerRpcRound);
	if (!HasLocalNetOwner()) UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Owner RPC reached observer slot=%d"), Slot);
}

void ARmtProbe::ObserverRound_Implementation(uint64 RoundStamp)
{
	if (HasAuthority()) return;
	RecordRpc(TEXT("observer"), RoundStamp, ObserverRpcRound);
	if (HasLocalNetOwner()) UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Observer RPC reached owner slot=%d"), Slot);
}

void ARmtProbe::Pulse_Implementation(uint64 RoundStamp)
{
	// This test uses lossless loopback. Unreliable RPCs are not retried by the plugin.
	if (!HasAuthority()) RecordRpc(TEXT("pulse"), RoundStamp, PulseRound);
}

bool ARmtProbe::Received(int32 Round, bool bOwner) const
{
	const int32 Value = Slot * 100 + Round;
	return !HasAuthority() && ServerOnly == 0 && Sequence == Round && Stamp == StampFor(Slot, Round) &&
		bEnabled == (Round % 2 == 0) && Label == LabelFor(Slot, Round) && Code == CodeBase + Value &&
		PackedState.Value == (bEnabled ? 0 : Value) && PackedState.Tag == (bEnabled ? 0 : Round) &&
		OwnerValue == (bOwner ? 10000 + Value : 0) && ObserverValue == (bOwner ? 0 : 20000 + Value) &&
		AnnouncedRound == Round && PulseRound == Round &&
		OwnerRpcRound == (bOwner ? Round : 1) && ObserverRpcRound == (bOwner ? 1 : Round);
}

void ARmtProbe::LogPending(int32 Round, bool bOwner) const
{
	UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_PENDING expected=%d slot=%d owner=%d seq=%d stamp=%llu private=%d simulated=%d never=%d multicast=%d directed=%d observer=%d pulse=%d finish=%d packed=%u/%u"),
		Round, Slot, bOwner, Sequence, Stamp, OwnerValue, ObserverValue, ServerOnly, AnnouncedRound,
		OwnerRpcRound, ObserverRpcRound, PulseRound, bConfirmed, uint32(PackedState.Value), uint32(PackedState.Tag));
}

bool ARmtProbe::CheckNotifications(int32 Round, bool bOwner) const
{
	if (SlotCount != 1 || SequenceCount != Round || StampCount != Round || EnabledCount != Round || LabelCount != Round ||
		PackedStateCount != Round || CodeCount != Round || OwnerCount != (bOwner ? Round : 0) || ObserverCount != (bOwner ? 0 : Round))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Notifications slot=%d slotCount=%d round=%d owner=%d sequence=%d stamp=%d enabled=%d label=%d code=%d private=%d simulated=%d packed=%d"),
			Slot, SlotCount, Round, bOwner, SequenceCount, StampCount, EnabledCount, LabelCount, CodeCount, OwnerCount, ObserverCount, PackedStateCount);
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

	URmtGameInstance* State = CastChecked<URmtGameInstance>(GetGameInstance());
	if (!ReconnectURL().IsEmpty() && !State->bReconnectReady)
	{
		const UNetDriver* Driver = GetWorld()->GetNetDriver();
		const UGameNetConnection* Primary = Driver ? Cast<UGameNetConnection>(Driver->ServerConnection.Get()) : nullptr;
		if (!Primary || !Primary->LocalPlayerId) return;
		if (!State->WarmupWire)
		{
			// Only the literal loopback endpoint and the current server port are legal.
			// No URL options, paths or DNS names can be introduced by the command line.
			const int32 Port = Primary->GetTsRepPrimaryDSPort();
			const FString Expected = FString::Printf(TEXT("%s:%d"),
				FParse::Param(FCommandLine::Get(), TEXT("TsRepPrimaryIPv6")) ? TEXT("[::1]") : TEXT("127.0.0.1"), Port);
			if (!Port || ReconnectURL() != Expected)
			{
				UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Invalid reconnect endpoint"));
				return;
			}
			State->WarmupWire = Wire;
			State->WarmupPlayer = Primary->LocalPlayerId;
			State->WarmupController = this;
			UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_RECONNECT_TRAVEL player=%llu wire=%llu"), State->WarmupPlayer, Wire);
			ClientTravel(Expected, TRAVEL_Absolute);
			return;
		}
		if (State->WarmupController.Get() == this || State->WarmupWire == Wire || State->WarmupPlayer == Primary->LocalPlayerId) return;
		State->bReconnectReady = true;
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_RECONNECT_READY player=%llu wire=%llu"), Primary->LocalPlayerId, Wire);
	}

	// Acknowledge only once all actors on this client have reached the same round.
	// Actor channels, property packets and each RPC stream can arrive in any order.
	const int32 Round = FMath::Min(NextRound, LastRound);
	const bool bFinalCheck = NextRound > LastRound;
	const double Now = FPlatformTime::Seconds();
	const bool bLogPending = Now >= NextDiagnostic;
	if (bLogPending) NextDiagnostic = Now + 5.0;

	ARmtProbe* Owned = nullptr;
	TSet<int32> Slots;
	uint64 VisibleSum = 0;
	for (TActorIterator<ARmtProbe> It(GetWorld()); It; ++It)
	{
		const bool bOwner = It->GetOwner() == this;
		if (!It->Slot || !It->Received(Round, bOwner) || (bFinalCheck && !It->IsConfirmed()))
		{
			if (bLogPending) It->LogPending(Round, bOwner);
			return;
		}
		if (It->Slot < 1 || It->Slot > ClientCount() || Slots.Contains(It->Slot) || (bOwner && Owned))
		{
			UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Duplicate or invalid actor slot=%d owner=%d"), It->Slot, bOwner);
			return;
		}
		if (!It->CheckNotifications(Round, bOwner)) return;
		Slots.Add(It->Slot);
		if (bOwner) Owned = *It;
		VisibleSum += uint64(It->Slot) * (bOwner ? It->OwnerValue : It->ObserverValue);
	}
	if (Slots.Num() != ClientCount() || !Owned)
	{
		if (bLogPending) UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_PENDING slots=%d expected=%d owner=%d"), Slots.Num(), ClientCount(), Owned != nullptr);
		return;
	}

	if (Round == 1 && !State->LocalSlot)
	{
		State->LocalSlot = Owned->Slot;
		RegisterVariables();
	}
	if (State->LocalSlot != Owned->Slot || State->GlobalRound != Round || State->PersonalRound != Round)
	{
		if (bLogPending) UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_PENDING slot=%d expected=%d global=%d private=%d"),
			State->LocalSlot, Round, State->GlobalRound, State->PersonalRound);
		return;
	}
	if (bFinalCheck)
	{
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_CLIENT_PASS rounds=%d wire=%llu worker=%u owner=%d actors=%d"),
			LastRound, Wire, WorkerId, Owned->Slot, Slots.Num());
	}
	else
	{
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_RECEIVED round=%d owner=%d actors=%d sum=%llu"), Round, Owned->Slot, Slots.Num(), VisibleSum);
		RPC_THREE_PARAMS(this, ReportRound, Wire, Owned->Stamp, VisibleSum);
	}
	++NextRound;
}

void ARmtController::ReportRound_Implementation(uint64 WireSession, uint64 ReceivedStamp, uint64 VisibleSum)
{
	check(IsInGameThread());
	if (ARmtGameMode* Mode = GetWorld()->GetAuthGameMode<ARmtGameMode>())
	{
		Mode->ReceiveReport(this, WireSession, ReceivedStamp, VisibleSum);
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
	if (ClientCount() < 2 || ClientCount() > MaxSmokeClients || !GameSession ||
		(GameSession->MaxPlayers > 0 && GameSession->MaxPlayers < ClientCount()))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Requested clients=%d session capacity=%d"),
			ClientCount(), GameSession ? GameSession->MaxPlayers : 0);
		return;
	}
	if (!Cast<UGameNetDriver>(GetWorld()->GetNetDriver()) || !FTsRep::IsValid() || !VerifyWorkers())
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Replication driver or workers unavailable"));
		return;
	}
	RegisterVariables();
	UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_SERVER_READY workers=%d"), FTsRep::Thread().Num());
}

void ARmtGameMode::PostLogin(APlayerController* NewPlayer)
{
	Super::PostLogin(NewPlayer);
	if (StopFile().IsEmpty() || !IsRunningDedicatedServer()) return;
	if (!WarmupPlayer && FParse::Param(FCommandLine::Get(), TEXT("RmtReconnect")))
	{
		const UGameNetConnection* Primary = Cast<UGameNetConnection>(NewPlayer->GetNetConnection());
		if (!Primary || !Primary->LocalPlayerId)
		{
			UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Missing warmup player identity"));
			return;
		}
		WarmupController = NewPlayer;
		WarmupPlayer = Primary->LocalPlayerId;
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_RECONNECT_WARMUP player=%llu"), WarmupPlayer);
		return;
	}
	if (Controllers.Num() >= ClientCount())
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Unexpected extra connection"));
		return;
	}
	Controllers.Add(NewPlayer);
	// Keep the late-join snapshot exercise. In large sessions, avoid
	// opening every actor channel on the last client's first native pass.
	if (Controllers.Num() <= ImmediateProbeCount) SpawnProbe(NewPlayer);
}

void ARmtGameMode::Logout(AController* Exiting)
{
	if (Exiting && Exiting == WarmupController.Get())
	{
		WarmupController = nullptr;
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_RECONNECT_LOGOUT player=%llu"), WarmupPlayer);
	}
	Super::Logout(Exiting);
}

void ARmtGameMode::SpawnProbe(APlayerController* ProbeOwner)
{
	if (!IsValid(ProbeOwner))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Lost a player during setup"));
		return;
	}
	FActorSpawnParameters Params;
	Params.Owner = ProbeOwner;
	ARmtProbe* Probe = GetWorld()->SpawnActor<ARmtProbe>(Params);
	if (!Probe)
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Could not spawn probe"));
		return;
	}
	Probes.Add(Probe);
	Probe->Slot = Probes.Num();
	Probe->Advance();
}

void ARmtGameMode::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (StopFile().IsEmpty()) return;
	CheckStopFile();
	if (Controllers.Num() != ClientCount()) return;
	if (Probes.Num() < ClientCount())
	{
		const UGameNetDriver* Driver = Cast<UGameNetDriver>(GetWorld()->GetNetDriver());
		if (!Driver || Driver->GetNativeReplicationPasses() == LastSetupPass) return;
		LastSetupPass = Driver->GetNativeReplicationPasses();
		const int32 End = FMath::Min(Probes.Num() + ProbeBatchSize, ClientCount());
		for (int32 Index = Probes.Num(); Index < End; ++Index) SpawnProbe(Controllers[Index]);
	}
	else if (NextPublishIndex != INDEX_NONE && FPlatformTime::Seconds() >= NextPublishTime)
	{
		PublishBatch();
	}
}

void ARmtGameMode::PublishBatch()
{
	// Each probe fans out to every client. Spread large rounds across
	// multiple worker passes while retaining the full all-client barrier.
	const int32 Batch = FMath::Clamp(MaxProbeRecipientsPerBatch / ClientCount(), 1, ProbeBatchSize);
	const int32 End = ClientCount() <= ImmediateProbeCount ? Probes.Num()
		: FMath::Min(NextPublishIndex + Batch, Probes.Num());
	while (NextPublishIndex < End)
	{
		ARmtProbe* Probe = Probes[NextPublishIndex++];
		if (bPublishingFinish) Probe->Confirm();
		else Probe->Advance();
	}
	if (NextPublishIndex != Probes.Num())
	{
		NextPublishTime = FPlatformTime::Seconds() + 0.16;
		return;
	}
	NextPublishIndex = INDEX_NONE;
	if (bPublishingFinish)
	{
		FTsRepEndpointLifecycleState Previous;
		if (WarmupPlayer && (WarmupController || (FTsRep::Cache().GetEndpointLifecycleState(WarmupPlayer, Previous) && Previous.bRouteActive)))
		{
			UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Warmup player still active after reconnect"));
			return;
		}
		UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_SERVER_PASS clients=%d rounds=%d"), ClientCount(), LastRound);
	}
}

void ARmtGameMode::ReceiveReport(ARmtController* Controller, uint64 WireSession, uint64 ReceivedStamp, uint64 VisibleSum)
{
	const UGameNetConnection* Connection = Cast<UGameNetConnection>(Controller->GetNetConnection());
	const uint64 Player = Connection ? Connection->LocalPlayerId : 0;
	ARmtProbe* Owned = nullptr;
	uint64 ExpectedSum = 0;
	for (ARmtProbe* Probe : Probes)
	{
		const bool bOwner = Probe->GetOwner() == Controller;
		if (bOwner) Owned = Probe;
		ExpectedSum += uint64(Probe->Slot) * (bOwner ? Probe->OwnerValue : Probe->ObserverValue);
	}
	FTsRepEndpointLifecycleState Route;
	if (NextPublishIndex != INDEX_NONE || Probes.Num() != ClientCount() || !Owned || !Player || !WireSession || ReceivedStamp != Owned->Stamp ||
		VisibleSum != ExpectedSum ||
		!FTsRep::Cache().GetEndpointLifecycleState(Player, Route) || !Route.bRouteActive ||
		Route.PrimarySessionToken != Connection->TsRepPrimarySessionToken || Route.WireSessionId != WireSession ||
		ReportedThisRound.Contains(Player) || (Owned->Sequence > 1 && WireByPlayer.FindRef(Player) != WireSession))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_SMOKE_FAIL Invalid report player=%llu wire=%llu stamp=%llu sum=%llu expected=%llu"),
			Player, WireSession, ReceivedStamp, VisibleSum, ExpectedSum);
		return;
	}
	WireByPlayer.Add(Player, WireSession);
	ReportedThisRound.Add(Player);
	UE_LOG(LogTemp, Display, TEXT("RMT_SMOKE_REPORT player=%llu wire=%llu round=%d owner=%d"), Player, WireSession, Owned->Sequence, Owned->Slot);
	if (ReportedThisRound.Num() != ClientCount()) return;

	bPublishingFinish = Owned->Sequence == LastRound;
	if (!bPublishingFinish)
	{
		ReportedThisRound.Reset();
		FTsRep::Thread()[ERepFun_Variables]->PushNumber(TEXT("GlobalRound"), Owned->Sequence + 1);
	}
	NextPublishIndex = 0;
	PublishBatch();
}
