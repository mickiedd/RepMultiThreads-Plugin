// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "Tests/TsRepIPv6AcceptanceTypes.h"
#include "Engine/World.h"
#include "Engine/LocalPlayer.h"
#include "EngineUtils.h"
#include "GameFramework/SpectatorPawn.h"
#include "GameNetConnection.h"
#include "Misc/CommandLine.h"
#include "Misc/Crc.h"
#include "Misc/Parse.h"
#include "TsRepIPv6Diagnostics.h"
#include "TsRepEndpoint.h"
#include "TsRep.h"
#include "HAL/PlatformMisc.h"
#include "HAL/FileManager.h"

namespace
{
bool AcceptanceEnabled()
{
#if WITH_DEV_AUTOMATION_TESTS
	return FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance"));
#else
	return false;
#endif
}

double ServerStarted = 0;
double ClientStarted = 0;
bool DidTravel = false;
bool DidReconnect = false;
bool DidInjectLoss = false;
int32 WorldEpoch = 0;
// Controllers may be replaced during seamless travel while the primary and wire
// session survive. Keep the probe serial namespace tied to the wire session.
TMap<uint64, int32> ClientReportSerials;
constexpr int32 ExpectedBlobBytes = 8192;

TArray<uint8> MakeBlob(uint32 Generation)
{
	TArray<uint8> Bytes;
	Bytes.SetNumUninitialized(ExpectedBlobBytes);
	for (int32 Index = 0; Index < Bytes.Num(); ++Index) Bytes[Index] = uint8(Index * 37 + 11 + Generation * 13);
	for (int32 Index = 0; Index < 4; ++Index) Bytes[Index] = uint8(Generation >> (Index * 8));
	return Bytes;
}

void MaybeExitAcceptance()
{
	static const double Started = FPlatformTime::Seconds();
	static bool Requested = false;
	float ExitAfter = 0;
	FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceExitAfter="), ExitAfter);
	FString StopFile;
	FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceStopFile="), StopFile);
	const bool StopRequested = !StopFile.IsEmpty() && IFileManager::Get().FileExists(*StopFile);
	if (!Requested && (StopRequested || (ExitAfter > 0 && FPlatformTime::Seconds() - Started >= ExitAfter)))
	{
		Requested = true;
		UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Diagnostics %s"), *TsRepIPv6Diagnostics::Snapshot().ToJson());
		UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Exit elapsed=%.3f"), FPlatformTime::Seconds() - Started);
		FPlatformMisc::RequestExit(false);
	}
}

int32 MissingInRange(const TSet<int32>& Received, int32 First, int32 Through)
{
	if (First <= 0 || Through < First) return 0;
	int32 Missing = 0;
	for (int32 Sequence = First; Sequence <= Through; ++Sequence)
		if (!Received.Contains(Sequence)) ++Missing;
	return Missing;
}

template<typename Parameters>
void SecondaryRPC(UObject* Object, FName Name, Parameters& Values)
{
	FTsRep::RPC().Exec(Object, Object->FindFunctionChecked(Name), reinterpret_cast<uint8*>(&Values), RPCCOND_SkipDS);
}
}

ATsRepIPv6AcceptanceActor::ATsRepIPv6AcceptanceActor(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	bReplicates = true;
	bAlwaysRelevant = true;
	PrimaryActorTick.bCanEverTick = true;
	SetNetUpdateFrequency(20.f);
}

void ATsRepIPv6AcceptanceActor::BeginPlay()
{
	if (AcceptanceEnabled())
	{
		FTsRep::AddNetType(this, TEXT("IPv6Sequence"), NS_Number, Reliable_All, false, COND_None, Visible_All);
		FTsRep::AddNetType(this, TEXT("IPv6Blob"), NS_Struct, Reliable_All, false, COND_None, Visible_All);
	}
	Super::BeginPlay();
}

void ATsRepIPv6AcceptanceActor::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!AcceptanceEnabled() || !HasAuthority() || GetWorld()->GetTimeSeconds() < NextUpdate) return;
	NextUpdate = GetWorld()->GetTimeSeconds() + 0.25;
	++ProducedSequence;
	FTsRep::Instance().Push(this, TEXT("IPv6Sequence"), double(ProducedSequence));
	if (ProducedSequence % 8 == 1) FTsRep::Instance().Push(this, TEXT("IPv6Blob"), MakeBlob(ProducedSequence));
	struct FSequenceParameter { int32 Sequence; } Parameters{ProducedSequence};
	SecondaryRPC(this, GET_FUNCTION_NAME_CHECKED(ATsRepIPv6AcceptanceActor, ProbeReliable), Parameters);
	SecondaryRPC(this, GET_FUNCTION_NAME_CHECKED(ATsRepIPv6AcceptanceActor, ProbeUnreliable), Parameters);
}

bool ATsRepIPv6AcceptanceActor::ExecuteDelegate(const FString& Key, void* Value,
	ETsNetSerializationParamType Type, int32 DataSize)
{
	if (AcceptanceEnabled() && Key == TEXT("IPv6Sequence") && Type == NS_Number)
	{
		LastSequence = int32(*static_cast<double*>(Value));
		return true;
	}
	if (AcceptanceEnabled() && Key == TEXT("IPv6Blob") && Type == NS_Struct)
	{
		const TArray<uint8>& Bytes = *static_cast<TArray<uint8>*>(Value);
		BlobBytes = Bytes.Num();
		BlobGeneration = 0;
		if (Bytes.Num() >= 4)
			for (int32 Index = 0; Index < 4; ++Index) BlobGeneration |= uint32(Bytes[Index]) << (Index * 8);
		BlobCRC = FCrc::MemCrc32(Bytes.GetData(), Bytes.Num());
		return true;
	}
	return Super::ExecuteDelegate(Key, Value, Type, DataSize);
}

void ATsRepIPv6AcceptanceActor::ProbeReliable_Implementation(int32 Sequence)
{
	if (!AcceptanceEnabled() || HasAuthority()) return;
	if (Sequence <= 0) return;
	if (FirstReliable == 0) FirstReliable = Sequence;
	if (ReliableSequences.Contains(Sequence)) ++DuplicateReliable;
	ReliableSequences.Add(Sequence);
}

int32 ATsRepIPv6AcceptanceActor::MissingReliableThrough(int32 Through) const
{
	return MissingInRange(ReliableSequences, FirstReliable, Through);
}

void ATsRepIPv6AcceptanceActor::ProbeUnreliable_Implementation(int32 Sequence)
{
	if (AcceptanceEnabled() && !HasAuthority()) UnreliableSequences.Add(Sequence);
}

ATsRepIPv6AcceptanceController::ATsRepIPv6AcceptanceController(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	PrimaryActorTick.bCanEverTick = true;
}

void ATsRepIPv6AcceptanceController::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!AcceptanceEnabled() || HasAuthority()) return;
	MaybeExitAcceptance();
	// Seamless travel can tick both the retained predecessor and the replacement
	// controller briefly. Only the controller owned by this LocalPlayer may issue
	// probe serials/RPCs; the old object's delivery obligation has ended.
	const ULocalPlayer* Local = GetLocalPlayer();
	if (!Local || Local->PlayerController != this) return;
	if (GetWorld()->GetTimeSeconds() < NextReport) return;
	NextReport = GetWorld()->GetTimeSeconds() + 1;
	if (ClientStarted == 0) ClientStarted = FPlatformTime::Seconds();
	FTsRepRunnable* Main = FTsRep::Thread()[ERepFun_Main];
	if (!Main || Main->GetActiveWireSessionId() == 0) return;
	const double Now = FPlatformTime::Seconds();
	const uint64 PlayerId = Main->ClientPlayerId.Load();
	const bool bForcedRebindMode = FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptancePendingReliableForcedRebind"));
	const bool bI03Mode = FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceI03SamePlayerId"));
	if (bForcedRebindMode || bI03Mode || FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptancePendingReliableAckLoss")))
	{
		FString ArmedFile;
		FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceAckLossArmedFile="), ArmedFile);
		if (!ArmedFile.IsEmpty() && IFileManager::Get().FileExists(*ArmedFile))
		{
			const uint64 Wire = Main->GetActiveWireSessionId();
			UGameNetConnection* PrimaryConnection = Cast<UGameNetConnection>(GetNetConnection());
			const uint64 Primary = PrimaryConnection ? PrimaryConnection->TsRepPrimarySessionToken : uint64(0);
			const int32 Pending = FTsRep::Cache().ReliableRPCs.NumPending();
			const int32 LatestReportSerial = ClientReportSerials.FindRef(Wire);
			if (!bAckLossArmSeen)
			{
				bAckLossArmSeen = true;
				AckLossStartReportSerial = LatestReportSerial;
			}
			if (!bAckLossPendingSeen && LatestReportSerial > AckLossStartReportSerial && Pending > 0)
			{
				bAckLossPendingSeen = true;
				AckLossWireSession = Wire;
				AckLossPrimarySessionToken = Primary;
				AckLossReportSerial = LatestReportSerial;
				UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.PendingReliable player=%llu wire=%llu primary=%llu report_serial=%d pending=%d"),
					PlayerId, Wire, Primary, AckLossReportSerial, Pending);
			}
			if (bAckLossPendingSeen && !bAckLossDrainSeen && Pending == 0 &&
				Wire == AckLossWireSession && Primary == AckLossPrimarySessionToken)
			{
				bAckLossDrainSeen = true;
				UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.AckDrain player=%llu wire=%llu primary=%llu report_serial=%d pending=0"),
					PlayerId, Wire, Primary, AckLossReportSerial);
			}
			// Keep one real C2S reliable RPC outstanding while its downstream ACK is
			// withheld. The forced-rebind case requests replacement only after the
			// runner has observed this receipt and a production resend.
			if (bAckLossPendingSeen && !bAckLossDrainSeen)
			{
				FString ForceRebindFile;
				FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceForceRebindFile="), ForceRebindFile);
				if (bForcedRebindMode && !bForcedRebindQueued && !ForceRebindFile.IsEmpty() &&
					IFileManager::Get().FileExists(*ForceRebindFile) && PrimaryConnection &&
					Primary != 0 && Primary == AckLossPrimarySessionToken && Wire == AckLossWireSession && Pending > 0)
				{
					const auto RemoteAddress = PrimaryConnection->GetRemoteAddr();
					const uint16 OldDSPort = PrimaryConnection->GetTsRepPrimaryDSPort();
					FTsRepEndpointKey Endpoint;
					if (RemoteAddress.IsValid() && OldDSPort != 0 &&
						FTsRepEndpointKey::FromInternetAddr(*RemoteAddress, Endpoint, /*bAllowLoopback=*/true))
					{
						const uint16 NewDSPort = OldDSPort == MAX_uint16 ? OldDSPort - 1 : OldDSPort + 1;
						Main->PushInitRouterSocket(Endpoint, NewDSPort, PrimaryConnection);
						bForcedRebindQueued = true;
						UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.ForcedRebindQueued player=%llu wire=%llu primary=%llu report_serial=%d pending=%d old_ds_port=%u new_ds_port=%u endpoint_family=IPv%u endpoint=[%s]"),
							PlayerId, Wire, Primary, AckLossReportSerial, Pending, OldDSPort, NewDSPort,
							Endpoint.IsIPv6() ? 6u : 4u, *Endpoint.ToString());
					}
				}
				return;
			}
		}
		FString ReconnectFile;
		FParse::Value(FCommandLine::Get(), bI03Mode
			? TEXT("TsRepAcceptanceI03ReconnectFile=")
			: TEXT("TsRepAcceptanceReconnectFile="), ReconnectFile);
		if (!DidReconnect && !ReconnectFile.IsEmpty() && IFileManager::Get().FileExists(*ReconnectFile))
		{
			DidReconnect = true;
			UGameNetConnection* PrimaryConnection = Cast<UGameNetConnection>(GetNetConnection());
			// The world URL also contains the map path, which is not a valid reconnect
			// destination after a network travel. Preserve the numeric primary tuple.
			const FString Destination = PrimaryConnection && PrimaryConnection->GetRemoteAddr().IsValid()
				? PrimaryConnection->GetRemoteAddr()->ToString(true) : FString();
			if (Destination.IsEmpty()) return;
			UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Reconnect trigger=%s player=%llu wire=%llu primary=%llu destination=%s"),
				bI03Mode ? TEXT("i03_same_player") : TEXT("pending_reliable_ack_loss"),
				PlayerId, Main->GetActiveWireSessionId(),
				PrimaryConnection ? PrimaryConnection->TsRepPrimarySessionToken : uint64(0), *Destination);
			ClientTravel(Destination, TRAVEL_Absolute);
			return;
		}
	}
	if (EstablishedAt == 0) EstablishedAt = Now;
	float LossAfter = 0, LossDuration = 3, LossPercent = 100, LossSettle = 5;
	FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceLossAfter="), LossAfter);
	FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceLossDuration="), LossDuration);
	FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceLossPercent="), LossPercent);
	FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceLossSettle="), LossSettle);
	const bool LossConfigValid = LossAfter > 0 && LossDuration >= 1 && LossDuration <= 30 &&
		LossPercent > 0 && LossPercent <= 100 && LossSettle >= 2 && LossSettle <= 60;
	for (TActorIterator<ATsRepIPv6AcceptanceActor> It(GetWorld()); It; ++It)
	{
		if (!DidInjectLoss && LossConfigValid && Now - EstablishedAt >= LossAfter && It->FirstReliable > 0 && It->BlobGeneration > 0)
		{
			DidInjectLoss = true;
			bLossActive = true;
			LossStartedAt = Now;
			LossStartSequence = It->LastSequence;
			LossWireSession = Main->GetActiveWireSessionId();
			LossActor = *It;
			// Queue the existing production debug command on its owning rep thread.
			// Drop secondary data datagrams before receipt tracking; control/heartbeats stay live.
			Main->ExecCommand(EServerExecCmdType::Exec_NetLoss, 0, FString::SanitizeFloat(LossPercent));
			UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Loss phase=enabled command=queued scope=secondary_datagram_ingress percent=%.1f duration=%.1f start_sequence=%d wire=%llu player=%llu"),
				LossPercent, LossDuration, LossStartSequence, LossWireSession, PlayerId);
		}
		if (bLossActive && Now - LossStartedAt >= LossDuration)
		{
			Main->ExecCommand(EServerExecCmdType::Exec_NetLoss, 0, TEXT("0"));
			bLossActive = false;
			LossDisabledAt = Now;
			UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Loss phase=disabled command=queued scope=secondary_datagram_ingress sequence=%d wire=%llu player=%llu"),
				It->LastSequence, Main->GetActiveWireSessionId(), PlayerId);
		}
		// Exclude two seconds of in-flight tail and all RPCs emitted before this client
		// received its first probe. Permanent holes inside the settled interval must fail.
		const int32 ReliableThrough = FMath::Max(0, It->LastSequence - 8);
		const int32 ReliableMissing = It->MissingReliableThrough(ReliableThrough);
		struct FReportParameters
		{
			int32 ReportSerial, Sequence, ReliableCount, UnreliableCount, DuplicateCount, ReliableFirst, ReliableThrough, ReliableMissing, Bytes;
			uint32 BlobGeneration, CRC;
			uint64 WireSession;
		} Parameters{++ClientReportSerials.FindOrAdd(Main->GetActiveWireSessionId()), It->LastSequence, It->ReliableSequences.Num(), It->UnreliableSequences.Num(),
			It->DuplicateReliable, It->FirstReliable, ReliableThrough, ReliableMissing, It->BlobBytes, It->BlobGeneration, It->BlobCRC, Main->GetActiveWireSessionId()};
		// Server RPC must execute on the DS, so use the default RPC condition.
		FTsRep::RPC().Exec(this, FindFunctionChecked(GET_FUNCTION_NAME_CHECKED(ATsRepIPv6AcceptanceController, ReportProbe)),
			reinterpret_cast<uint8*>(&Parameters));
		struct FSequenceParameter { int32 Sequence; } Unreliable{It->LastSequence};
		FTsRep::RPC().Exec(this, FindFunctionChecked(GET_FUNCTION_NAME_CHECKED(ATsRepIPv6AcceptanceController, ReportUnreliable)),
			reinterpret_cast<uint8*>(&Unreliable));
		UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Client sequence=%d reliable=%d unreliable=%d duplicates=%d blob_bytes=%d blob_crc=%u wire=%llu report_serial=%d reliable_first=%d reliable_through=%d reliable_missing=%d blob_generation=%u player=%llu"),
			Parameters.Sequence, Parameters.ReliableCount, Parameters.UnreliableCount, Parameters.DuplicateCount,
			Parameters.Bytes, Parameters.CRC, Parameters.WireSession, Parameters.ReportSerial, Parameters.ReliableFirst,
			Parameters.ReliableThrough, Parameters.ReliableMissing, Parameters.BlobGeneration, PlayerId);
		if (LossDisabledAt > 0 && !bRecoveryReported && Now - LossDisabledAt >= LossSettle)
		{
			const int32 LostUnreliable = MissingInRange(It->UnreliableSequences, LossStartSequence + 1, ReliableThrough);
			const TArray<uint8> Expected = MakeBlob(It->BlobGeneration);
			const bool Recovered = LossActor.Get() == *It && Parameters.WireSession == LossWireSession &&
				ReliableThrough > LossStartSequence + 4 && ReliableMissing == 0 && It->DuplicateReliable == 0 &&
				It->BlobGeneration > uint32(LossStartSequence) &&
				It->BlobGeneration <= uint32(Parameters.Sequence) && It->BlobBytes == Expected.Num() &&
				It->BlobCRC == FCrc::MemCrc32(Expected.GetData(), Expected.Num()) && LostUnreliable > 0;
			UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Recovery valid=%d scope=secondary_datagram_ingress settled_seconds=%.1f start_sequence=%d through=%d reliable_missing=%d duplicates=%d unreliable_missing=%d blob_generation=%u wire=%llu player=%llu report_serial=%d sequence=%d"),
				Recovered, Now - LossDisabledAt, LossStartSequence, ReliableThrough, ReliableMissing,
				It->DuplicateReliable, LostUnreliable, It->BlobGeneration, Parameters.WireSession, PlayerId, Parameters.ReportSerial, Parameters.Sequence);
			// Retry the observation while recovery is still settling; success is sticky, while
			// the regular reports continue checking duplicates and holes for the rest of the run.
			bRecoveryReported = Recovered;
		}
	}
	float ReconnectAfter = 0;
	FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceReconnectAfter="), ReconnectAfter);
	if (!DidReconnect && ReconnectAfter > 0 && FPlatformTime::Seconds() - ClientStarted > ReconnectAfter)
	{
		DidReconnect = true;
		const FString Destination = GetWorld()->URL.ToString();
		UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Reconnect destination=%s"), *Destination);
		ClientTravel(Destination, TRAVEL_Absolute);
	}
}

void ATsRepIPv6AcceptanceController::EndPlay(const EEndPlayReason::Type EndPlayReason)
{
	if (AcceptanceEnabled() && !HasAuthority() && bLossActive && FTsRep::IsValid())
	{
		if (FTsRepRunnable* Main = FTsRep::Thread()[ERepFun_Main])
			Main->ExecCommand(EServerExecCmdType::Exec_NetLoss, 0, TEXT("0"));
		bLossActive = false;
		UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Loss phase=disabled command=queued reason=controller_endplay"));
	}
	Super::EndPlay(EndPlayReason);
}

void ATsRepIPv6AcceptanceController::ReportProbe_Implementation(int32 ReportSerial, int32 Sequence, int32 ReliableCount,
	int32 UnreliableCount, int32 DuplicateCount, int32 ReliableFirst, int32 ReliableThrough, int32 ReliableMissing,
	int32 Bytes, uint32 BlobGeneration, uint32 CRC, uint64 WireSession)
{
	if (!AcceptanceEnabled()) return;
	const UGameNetConnection* Connection = Cast<UGameNetConnection>(GetNetConnection());
	FTsRepEndpointLifecycleState Route;
	const bool CurrentRoute = Connection && FTsRep::Cache().GetEndpointLifecycleState(Connection->LocalPlayerId, Route) &&
		Route.bRouteActive && Route.PrimarySessionToken == Connection->TsRepPrimarySessionToken && Route.WireSessionId == WireSession;
	// The serial namespace survives travel, while each controller's delivery obligation
	// begins at its first report in this wire session. A replacement route starts a new
	// reliability namespace; only the currently authenticated route may reset this state.
	if (CurrentRoute && ReportWireSession != WireSession)
	{
		ReportWireSession = WireSession;
		FirstReportSerial = 0;
		ReceivedReportSerials.Reset();
		DuplicateReports = 0;
	}
	if (FirstReportSerial == 0) FirstReportSerial = ReportSerial;
	if (ReceivedReportSerials.Contains(ReportSerial)) ++DuplicateReports;
	ReceivedReportSerials.Add(ReportSerial);
	const int32 UpstreamMissing = MissingInRange(ReceivedReportSerials, FirstReportSerial, ReportSerial - 2);
	const TArray<uint8> Expected = MakeBlob(BlobGeneration);
	const bool Valid = Sequence > 8 && ReliableCount > 4 && UnreliableCount > 0 && DuplicateCount == 0 &&
		ReliableFirst > 0 && ReliableThrough >= ReliableFirst + 4 && ReliableThrough <= Sequence && ReliableMissing == 0 &&
		DuplicateReports == 0 && UpstreamMissing == 0 && BlobGeneration > 0 && BlobGeneration <= uint32(Sequence) &&
		Bytes == Expected.Num() && CRC == FCrc::MemCrc32(Expected.GetData(), Expected.Num()) && WireSession != 0 && CurrentRoute;
	UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.ServerReport valid=%d epoch=%d player=%llu sequence=%d reliable=%d unreliable=%d duplicates=%d blob_bytes=%d blob_crc=%u wire=%llu report_serial=%d reliable_first=%d reliable_through=%d reliable_missing=%d blob_generation=%u upstream_missing=%d upstream_duplicates=%d server_wire=%llu"),
		Valid, WorldEpoch, Connection ? Connection->LocalPlayerId : 0, Sequence, ReliableCount, UnreliableCount,
		DuplicateCount, Bytes, CRC, WireSession, ReportSerial, ReliableFirst, ReliableThrough, ReliableMissing,
		BlobGeneration, UpstreamMissing, DuplicateReports, CurrentRoute ? Route.WireSessionId : uint64(0));
}

void ATsRepIPv6AcceptanceController::ReportUnreliable_Implementation(int32 Sequence)
{
	if (!AcceptanceEnabled()) return;
	const UGameNetConnection* Connection = Cast<UGameNetConnection>(GetNetConnection());
	FTsRepEndpointLifecycleState Route;
	const bool CurrentRoute = Connection && FTsRep::Cache().GetEndpointLifecycleState(Connection->LocalPlayerId, Route) &&
		Route.bRouteActive && Route.PrimarySessionToken == Connection->TsRepPrimarySessionToken;
	UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.UpstreamUnreliable sequence=%d player=%llu wire=%llu"),
		Sequence, Connection ? Connection->LocalPlayerId : uint64(0), CurrentRoute ? Route.WireSessionId : uint64(0));
}

ATsRepIPv6AcceptanceGameMode::ATsRepIPv6AcceptanceGameMode(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	PlayerControllerClass = ATsRepIPv6AcceptanceController::StaticClass();
	DefaultPawnClass = ASpectatorPawn::StaticClass();
	bUseSeamlessTravel = true;
	PrimaryActorTick.bCanEverTick = true;
}

void ATsRepIPv6AcceptanceGameMode::BeginPlay()
{
	Super::BeginPlay();
	if (!AcceptanceEnabled()) return;
	if (ServerStarted == 0) ServerStarted = FPlatformTime::Seconds();
	++WorldEpoch;
	GetWorld()->SpawnActor<ATsRepIPv6AcceptanceActor>();
	UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.WorldReady epoch=%d"), WorldEpoch);
}

void ATsRepIPv6AcceptanceGameMode::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!AcceptanceEnabled()) return;
	MaybeExitAcceptance();
	float TravelAfter = 0;
	FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceTravelAfter="), TravelAfter);
	if (!DidTravel && TravelAfter > 0 && FPlatformTime::Seconds() - ServerStarted > TravelAfter)
	{
		DidTravel = true;
		UE_LOG(LogTemp, Display, TEXT("TsRep.Acceptance.Travel"));
		GetWorld()->ServerTravel(TEXT("/Engine/Maps/Entry?game=/Script/RepMultiThreads.TsRepIPv6AcceptanceGameMode"));
	}
}
