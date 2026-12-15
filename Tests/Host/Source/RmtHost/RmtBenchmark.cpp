// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "RmtBenchmark.h"

#include "RmtBenchMetrics.h"
#include "Algo/BinarySearch.h"
#include "Containers/Ticker.h"
#include "Engine/Engine.h"
#include "Engine/NetConnection.h"
#include "Engine/NetDriver.h"
#include "Engine/World.h"
#include "EngineUtils.h"
#include "GameFramework/SpectatorPawn.h"
#include "HAL/IConsoleManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/FileHelper.h"
#include "Misc/Parse.h"
#include "Net/UnrealNetwork.h"
#include "TsRep.h"

static bool RmtUncapped()
{
	static const bool bEnabled = FParse::Param(FCommandLine::Get(), TEXT("RmtUncapped"));
	return bEnabled;
}

float URmtBenchEngine::GetMaxTickRate(float DeltaTime, bool bAllowFrameRateSmoothing) const
{
	return RmtUncapped() ? 0.f : Super::GetMaxTickRate(DeltaTime, bAllowFrameRateSmoothing);
}

namespace RmtBench
{
// One world per process. Phase and update IDs are shared by both backends.
// Each process reads the same machine's performance counter for loopback latency.
int32 Clients = 5;
constexpr int32 Group = 20;
FString Mode, Dir, Csv, MetricsRow;
TArray<int32> Loads;
int32 Phase = 0, Count = 0, Hz = 10, Warmup = 0, Steps = 0, Seed = 1;
bool bWorkers = false, bFailed = false;
// Optional recovery runs use the plugin's own secondary transport simulator.
// Keep UE's primary actor channel and the client-to-server echo path untouched.
bool bLossBurst = false;
int32 LagMs = 0;
double ResumeDeliveryAt = 0.0;
double NextPoll = 0, Deadline = 0;
TArray<ARmtBenchController*> Peers;
TArray<AActor*> Actors;
AActor* Owned = nullptr;
FRmtBenchMetrics Metrics;
enum class EState { Joining, Setup, Warming, Measuring, Draining, Finished };
EState State = EState::Joining;
double Start = 0;
int32 Step = 0, SetupSlot = 0, SetupBatch = 8;
double NextSetupBatch = 0;
double DrainStarted = 0;
int32 TimedEchoes = 0;
TArray<float> Properties, Events, RoundTrips;
TBitArray<> SeenProperties, SeenEvents, SeenEchoes;

// Every client needs one owned RPC target. Only the first Count probes ever
// change during warmup and measurement, even when there are more clients.
int32 ProbeCount() { return FMath::Max(Count, Clients); }

void Save(const FString& Name, const FString& Text, bool bAppend = false)
{
	if (!FFileHelper::SaveStringToFile(Text, *(Dir / Name), FFileHelper::EEncodingOptions::ForceUTF8WithoutBOM,
		&IFileManager::Get(), bAppend ? FILEWRITE_Append : 0))
	{
		UE_LOG(LogTemp, Fatal, TEXT("RMT_BENCH_FAIL could not write %s"), *Name);
	}
}

void Fail(const FString& Reason)
{
	if (bFailed) return;
	bFailed = true;
	UE_LOG(LogTemp, Error, TEXT("RMT_BENCH_FAIL phase=%d %s"), Phase, *Reason);
	Save(TEXT("fail.flag"), Reason);
}

void SetTransportSimulation(EServerExecCmdType Command, int32 Value)
{
	FTsRepRunnable* Worker = FTsRep::Thread()[ERepFun_Main];
	if (!Worker || !Worker->IsRunning())
	{
		Fail(TEXT("Secondary transport worker unavailable for the recovery exercise"));
		return;
	}
	Worker->ExecCommand(Command, 0, FString::FromInt(Value));
}

void Poll()
{
	const double Now = FPlatformTime::Seconds();
	if (Now < NextPoll) return;
	NextPoll = Now + .25;
	if (State != EState::Finished && Deadline && Now > Deadline)
	{
		Fail(FString::Printf(TEXT("Timeout at stage=%d actors=%d properties=%d events=%d echoes=%d"),
			int32(State), Count, Properties.Num(), Events.Num(), RoundTrips.Num()));
	}
}

void Configure(UWorld* World, bool bServer)
{
	const TCHAR* Cmd = FCommandLine::Get();
	FParse::Value(Cmd, TEXT("RmtBenchDir="), Dir);
	int32 Index = 0;
	FParse::Value(Cmd, TEXT("RmtClientIndex="), Index);
	// A disconnected client may no longer have a controller. Service stop requests
	// on the process ticker and keep the server alive until all clients have exited.
	FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([bServer, Index, ExitTime = 0.0](float) mutable
	{
		if (!FPaths::FileExists(Dir / TEXT("stop.flag"))) return true;
		State = EState::Finished;
		if (bServer && !FPaths::FileExists(Dir / TEXT("server-stop.flag"))) return true;
		// Stagger process teardown after the last measurement. Simultaneous
		// editor shutdown can stall after the log has already closed.
		if (!bServer)
		{
			const double Now = FPlatformTime::Seconds();
			if (ExitTime == 0.0) ExitTime = Now + 0.125 * Index;
			if (Now < ExitTime) return true;
		}
		FPlatformMisc::RequestExit(false);
		return false;
	}), .25f);
	FParse::Value(Cmd, TEXT("RmtMode="), Mode);
	bWorkers = Mode != TEXT("Native");
	FString Input;
	int32 Seconds = 10, Repeats = 1;
	FParse::Value(Cmd, TEXT("RmtBenchHz="), Hz);
	FParse::Value(Cmd, TEXT("RmtBenchSeconds="), Seconds);
	bLossBurst = FParse::Param(Cmd, TEXT("RmtLossBurst"));
	FParse::Value(Cmd, TEXT("RmtLagMs="), LagMs);
	if (LagMs < 0 || LagMs > 250 || ((LagMs || bLossBurst) && !bWorkers) ||
		(bLossBurst && (Hz < 10 || Seconds < 3)))
	{
		Fail(TEXT("Recovery needs workers, 0-250 ms lag and at least 3 seconds at 10 Hz or higher for loss"));
		return;
	}
	FParse::Value(Cmd, TEXT("RmtBenchRepeats="), Repeats);
	FParse::Value(Cmd, TEXT("RmtBenchSeed="), Seed);
	FParse::Value(Cmd, TEXT("RmtSetupBatch="), SetupBatch);
	FParse::Value(Cmd, TEXT("RmtClientCount="), Clients);
	FParse::Value(Cmd, TEXT("RmtBenchLoads="), Input, false);
	TArray<FString> Tokens;
	Input.ParseIntoArray(Tokens, TEXT(","));
	if (Clients < 2 || Clients > 60 || (!bServer && (Index < 1 || Index > Clients)))
	{
		Fail(TEXT("Invalid client count or index"));
		return;
	}
	if (Tokens.IsEmpty() || Repeats < 1 || Repeats * Tokens.Num() > 127 ||
		SetupBatch <= 0 || Hz < 1 || Hz > 30 || Seconds < 1 || (Seconds + 2) * Hz > 4095)
	{
		Fail(TEXT("Invalid benchmark duration, frequency or phase count"));
		return;
	}
	for (int32 Repeat = 0; Repeat < Repeats; ++Repeat)
	{
		for (const FString& Token : Tokens)
		{
			const int32 Load = FCString::Atoi(*Token);
			if (Load < 1 || Load > 4095) { Fail(TEXT("Use 1 to 4095 active actors")); return; }
			Loads.Add(Load);
		}
	}
	Warmup = Hz * 2;
	Steps = Seconds * Hz;
	const bool bUncapped = RmtUncapped();
	GEngine->SetMaxFPS(bUncapped ? 0.f : (bServer ? 30.f : 60.f));
	UNetDriver* Driver = World->GetNetDriver();
	const FString Actual = GetPathNameSafe(Driver ? Driver->GetClass() : nullptr);
	const TCHAR* Expected = bWorkers ? TEXT("/Script/RepMultiThreads.GameNetDriver") : TEXT("/Script/OnlineSubsystemUtils.IpNetDriver");
	const float Interval = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.MaxTsPendingTickRate"))->GetFloat();
	const int32 Stats = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.IsTsRepThreadStatEnabled"))->GetInt();
	if (Actual != Expected || Stats != 0 || (bWorkers && !FMath::IsNearlyEqual(Interval, Mode == TEXT("WorkersTick") ? 0.f : .1f)))
	{
		Fail(FString::Printf(TEXT("Unexpected settings driver=%s stats=%d interval=%f"), *Actual, Stats, Interval));
		return;
	}
	const float EffectiveRate = GEngine->GetMaxTickRate(0.f);
	if (bUncapped && (GEngine->GetMaxFPS() != 0.f || EffectiveRate != 0.f ||
		GEngine->bUseFixedFrameRate || FApp::UseFixedTimeStep() || FApp::IsBenchmarking()))
	{
		Fail(FString::Printf(TEXT("Unexpected frame cap maxfps=%.3f effective=%.3f or fixed time step"), GEngine->GetMaxFPS(), EffectiveRate));
		return;
	}
	if (bServer && (Driver->GetNetServerMaxTickRate() != (bUncapped ? 0 : 30) ||
		(bWorkers ? !FTsRep::IsValid() || FTsRep::Thread().Num() != 8 : FTsRep::IsValid())))
	{
		Fail(FString::Printf(TEXT("Unexpected server tick or worker count rate=%d workers=%d"), Driver->GetNetServerMaxTickRate(), FTsRep::Thread().Num()));
		return;
	}
	UE_LOG(LogTemp, Display, TEXT("RMT_BENCH_CONFIG driver=%s mode=%s hz=%d steps=%d interval=%f stats=%d maxfps=%.1f workers=%d uncapped=%d effective=%.1f netrate=%d"),
		*Actual, *Mode, Hz, Steps, Interval, Stats, GEngine->GetMaxFPS(), FTsRep::Thread().Num(), bUncapped, EffectiveRate, Driver->GetNetServerMaxTickRate());
	if (bServer && LagMs)
	{
		SetTransportSimulation(EServerExecCmdType::Exec_NetLag, LagMs);
		if (bFailed) return;
		UE_LOG(LogTemp, Display, TEXT("RMT_RECOVERY_LAG requested_ms=%d"), LagMs);
	}
	Deadline = FPlatformTime::Seconds() + 600;
	Csv = bServer ? TEXT("server.csv") : FString::Printf(TEXT("client%d.csv"), Index);
	FString Head = TEXT("mode,phase,actors,hz,updates,events,");
	Head += bServer ? TEXT("echoes,echo_p50_ms,echo_p95_ms,") + FRmtBenchMetrics::Header()
		: TEXT("observed,property_p50_ms,property_p95_ms,rpcs,rpc_p50_ms,rpc_p95_ms,elapsed_s,frames,fps");
	Save(Csv, Head + TEXT("\n"));
	if (bServer) Save(TEXT("ready.flag"), Mode);
}

uint32 Micros()
{
	return uint32(uint64(FPlatformTime::Seconds() * 1000000.0));
}

uint64 MakeStamp(int32 Frame, int32 Slot, uint32 Time)
{
	const uint32 Id = (uint32(Phase) << 24) | (uint32(Frame) << 12) | uint32(Slot + 1);
	return (uint64(Id) << 32) | Time;
}

int32 ScoreOf(int32 Id) { return int32(uint32(Id) * 2654435761u ^ uint32(Seed)); }
int32 EnergyOf(int32 Id) { return int32(uint32(Id) * 2246822519u + uint32(Seed)); }
int32 SlotsPerStep() { return FMath::DivideAndRoundUp(Count, Group); }
int32 StepOf(uint64 Value) { return int32((Value >> 44) & 4095); }
int32 SlotOf(uint64 Value) { return int32((Value >> 32) & 4095) - 1; }
int32 PhaseOf(uint64 Value) { return int32(Value >> 56); }

template<class T>
void SetFields(T* Actor, uint64 Value)
{
	Actor->Status = int32(Value >> 32);
	Actor->Score = ScoreOf(Actor->Status);
	Actor->Energy = EnergyOf(Actor->Status);
	Actor->Stamp = Value;
	if constexpr (std::is_same_v<T, ARmtNativeLoad>)
	{
		Actor->ForceNetUpdate();
	}
}

template<class T>
bool ValidFields(T* Actor, int32 Slot, int32 Frame)
{
	const int32 Id = int32(MakeStamp(Frame, Slot, 0) >> 32);
	return Actor->Status == Id && Actor->Score == ScoreOf(Id) && Actor->Energy == EnergyOf(Id) &&
		int32(Actor->Stamp >> 32) == Id;
}

void ResetSamples()
{
	Properties.Reset(); Events.Reset(); RoundTrips.Reset();
	SeenProperties.Init(false, Steps * Count);
	SeenEvents.Init(false, Steps * SlotsPerStep());
	SeenEchoes.Init(false, Steps * SlotsPerStep() * Clients);
	Properties.Reserve(SeenProperties.Num());
	Events.Reserve(SeenEvents.Num());
	RoundTrips.Reserve(SeenEchoes.Num());
}

void Sample(uint64 Value, int32 Index, TBitArray<>& Seen, TArray<float>& Samples)
{
	if (!Seen.IsValidIndex(Index) || Seen[Index]) { Fail(TEXT("Invalid or duplicate delivery")); return; }
	Seen[Index] = true;
	Samples.Add(float(Micros() - uint32(Value)) * .001f);
}

void Property(uint64 Value)
{
	if (PhaseOf(Value) != Phase || StepOf(Value) <= Warmup) return;
	const int32 Slot = SlotOf(Value);
	if (Slot < 0 || Slot >= Count) { Fail(TEXT("Invalid stamp slot")); return; }
	Sample(Value, (StepOf(Value) - Warmup - 1) * Count + Slot, SeenProperties, Properties);
}

void Event(uint64 Value, int32 Payload)
{
	const int32 Slot = SlotOf(Value);
	if (PhaseOf(Value) != Phase || !Owned || Payload != ScoreOf(int32(Value >> 32)) || Slot < 0 || Slot >= Count || Slot % Group)
	{
		Fail(TEXT("Invalid multicast payload or ownership")); return;
	}
	if (StepOf(Value) > Warmup)
	{
		Sample(Value, (StepOf(Value)-Warmup-1) * SlotsPerStep() + Slot / Group, SeenEvents, Events);
		if (bLossBurst && Slot == 0 && StepOf(Value) == Warmup + 5)
		{
			// Drop live gameplay datagrams before receipt tracking. A later
			// reliable publish exposes the gap and initiates normal recovery.
			SetTransportSimulation(EServerExecCmdType::Exec_NetLoss, 100);
			ResumeDeliveryAt = FPlatformTime::Seconds() + 0.225;
			UE_LOG(LogTemp, Display, TEXT("RMT_RECOVERY_LOSS_BEGIN phase=%d step=5 duration_ms=225"), Phase);
		}
	}
	if (bWorkers) RPC_TWO_PARAMS(CastChecked<ARmtWorkerLoad>(Owned), Echo, Value, Payload);
	else CastChecked<ARmtNativeLoad>(Owned)->Echo(Value, Payload);
}

void Receipt(AActor* Actor, uint64 Value, int32 Payload)
{
	const ARmtBenchController* Controller = Cast<ARmtBenchController>(Actor->GetOwner());
	const int32 Slot = SlotOf(Value);
	if (!Controller || PhaseOf(Value) != Phase || Slot < 0 || Slot >= Count || Slot % Group || Payload != ScoreOf(int32(Value >> 32)))
	{
		Fail(TEXT("Invalid echo payload or owner")); return;
	}
	if (StepOf(Value) <= Warmup) return;
	const int32 Index = (StepOf(Value)-Warmup-1) * SlotsPerStep() + Slot / Group;
	Sample(Value, Index * Clients + Controller->ClientIndex-1, SeenEchoes, RoundTrips);
}

FString Distribution(TArray<float>& Samples)
{
	if (Samples.IsEmpty()) return TEXT("0,0,0");
	Samples.Sort();
	return FString::Printf(TEXT("%d,%.3f,%.3f"), Samples.Num(), Samples[(Samples.Num()-1)/2],
		Samples[FMath::CeilToInt(.95 * Samples.Num())-1]);
}

FString Prefix()
{
	return FString::Printf(TEXT("%s,%d,%d,%d,%d,%d,"), *Mode, Phase, Count, Hz, Steps*Count, Steps*SlotsPerStep());
}
}

ARmtNativeLoad::ARmtNativeLoad()
{
	bReplicates = true;
	bAlwaysRelevant = true;
	SetNetUpdateFrequency(30);
}

void ARmtNativeLoad::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const
{
	Super::GetLifetimeReplicatedProps(OutLifetimeProps);
	DOREPLIFETIME(ARmtNativeLoad, Status);
	DOREPLIFETIME(ARmtNativeLoad, Score);
	DOREPLIFETIME(ARmtNativeLoad, Energy);
	DOREPLIFETIME(ARmtNativeLoad, Stamp);
}

ARmtWorkerLoad::ARmtWorkerLoad(const FObjectInitializer& Initializer) : Super(Initializer)
{
	bReplicates = true;
	bAlwaysRelevant = true;
	SetNetUpdateFrequency(1);
	SetMinNetUpdateFrequency(1);
}

void ARmtWorkerLoad::PostActorCreated()
{
	REGISTER_ASYNC_PUBLIC_PROPERTY(Status);
	REGISTER_ASYNC_PUBLIC_PROPERTY(Score);
	REGISTER_ASYNC_PUBLIC_PROPERTY(Energy);
	REGISTER_ASYNC_PUBLIC_PROPERTY(Stamp);
	Super::PostActorCreated();
}

void ARmtNativeLoad::OnRep_Stamp() { RmtBench::Property(Stamp); }
void ARmtWorkerLoad::OnRep_Stamp() { RmtBench::Property(Stamp); }
void ARmtNativeLoad::Publish_Implementation(uint64 Value, int32 Payload)
{
	if (!HasAuthority()) RmtBench::Event(Value, Payload);
}
void ARmtWorkerLoad::Publish_Implementation(uint64 Value, int32 Payload)
{
	if (!HasAuthority()) RmtBench::Event(Value, Payload);
}
void ARmtNativeLoad::Echo_Implementation(uint64 Value, int32 Payload) { RmtBench::Receipt(this, Value, Payload); }
void ARmtWorkerLoad::Echo_Implementation(uint64 Value, int32 Payload) { RmtBench::Receipt(this, Value, Payload); }

namespace RmtBench
{
template<class T>
bool AllFieldsReady(ARmtBenchController* PC, int32 Frame)
{
	TBitArray<> Found(false, ProbeCount());
	int32 Num = 0;
	AActor* OwnerActor = nullptr;
	for (TActorIterator<T> It(PC->GetWorld()); It; ++It)
	{
		const int32 Slot = SlotOf(It->Stamp);
		if (!Found.IsValidIndex(Slot) || Found[Slot] || !ValidFields(*It, Slot, Slot < Count ? Frame : 0)) return false;
		if (It->GetOwner() == PC)
		{
			if (OwnerActor) { Fail(TEXT("Multiple owned probes")); return false; }
			OwnerActor = *It;
		}
		Found[Slot] = true;
		++Num;
	}
	if (Num != ProbeCount() || !OwnerActor) return false;
	Owned = OwnerActor;
	return true;
}

void ServerSetup()
{
	++Phase;
	if (!Loads.IsValidIndex(Phase - 1))
	{
		UE_LOG(LogTemp, Display, TEXT("RMT_BENCH_PASS %s clients=%d"), *Mode, Clients);
		State = EState::Finished;
		Save(TEXT("pass.flag"), Mode);
		return;
	}
	State = EState::Setup;
	Count = Loads[Phase-1];
	Deadline = FPlatformTime::Seconds() + 180;
	ResetSamples();
	for (ARmtBenchController* PC : Peers)
	{
		PC->bReady = PC->bCompleted = false;
		PC->Prepare(Phase, Count);
	}
	while (Actors.Num() > ProbeCount()) Actors.Pop()->Destroy();
	SetupSlot = 0;
	NextSetupBatch = 0;
	UE_LOG(LogTemp, Display, TEXT("RMT_BENCH_SETUP phase=%d load=%d batch=%d idle_echo_owners=%d"), Phase, Count, SetupBatch, ProbeCount() - Count);
}

// Stage construction deliberately precedes both warmup and timed replication.
// Use a large batch to reproduce a burst of simultaneous channel creation.
void CreateBatch(UWorld* World)
{
	const int32 Stop = FMath::Min(ProbeCount(), SetupSlot + SetupBatch);
	for (; SetupSlot < Stop; ++SetupSlot)
	{
		const int32 Slot = SetupSlot;
		if (Actors.Num() <= Slot)
		{
			FActorSpawnParameters Params;
			if (Slot < Clients) Params.Owner = Peers[Slot];
			AActor* Actor = World->SpawnActor<AActor>(bWorkers ? ARmtWorkerLoad::StaticClass() : ARmtNativeLoad::StaticClass(), Params);
			if (!Actor) { Fail(TEXT("Spawn failed")); return; }
			Actors.Add(Actor);
		}
		const uint64 Stamp = MakeStamp(0, Slot, Micros());
		if (bWorkers) SetFields(CastChecked<ARmtWorkerLoad>(Actors[Slot]), Stamp);
		else
		{
			// Dormancy can close the channel used by client-to-server echoes.
			// Idle owners stay awake at 1 Hz, the same as worker probes.
			Actors[Slot]->SetNetUpdateFrequency(Slot < Count ? 30.f : 1.f);
			SetFields(CastChecked<ARmtNativeLoad>(Actors[Slot]), Stamp);
		}
	}
}

void EmitStep()
{
	const uint32 Time = Micros();
	for (int32 Slot = 0; Slot < Count; ++Slot)
	{
		const uint64 Stamp = MakeStamp(Step, Slot, Time);
		if (bWorkers)
		{
			ARmtWorkerLoad* Actor = CastChecked<ARmtWorkerLoad>(Actors[Slot]);
			SetFields(Actor, Stamp);
			if (Slot % Group == 0) RPC_TWO_PARAMS(Actor, Publish, Stamp, Actor->Score);
		}
		else
		{
			ARmtNativeLoad* Actor = CastChecked<ARmtNativeLoad>(Actors[Slot]);
			SetFields(Actor, Stamp);
			if (Slot % Group == 0) Actor->Publish(Stamp, Actor->Score);
		}
	}
}

void ServerTick(UWorld* World)
{
	Poll();
	if (bFailed || State == EState::Finished || Peers.Num() != Clients) return;
	const double Now = FPlatformTime::Seconds();
	if (State == EState::Joining || State == EState::Setup)
	{
		if (State == EState::Setup && SetupSlot < ProbeCount())
		{
			// Space channel creation by wall time on uncapped servers. Both
			// drivers finish the same setup before the warm-up and timed window.
			if (Now >= NextSetupBatch)
			{
				CreateBatch(World);
				NextSetupBatch = Now + (Clients > 20 ? 0.16 : 0.0);
			}
			return;
		}
		for (ARmtBenchController* PC : Peers) if (!PC->bReady) return;
		if (State == EState::Joining)
		{
			for (ARmtBenchController* PC : Peers)
			{
				UE_LOG(LogTemp, Display, TEXT("RMT_BENCH_PEER index=%d speed=%d"), PC->ClientIndex, PC->GetNetConnection()->CurrentNetSpeed);
			}
			Metrics.Install(World);
			ServerSetup();
			return;
		}
		State = EState::Warming;
		Start = Now;
		Step = 0;
		Deadline = Now + 3.0 * Steps / Hz + 120;
	}
	if (State == EState::Draining)
	{
		for (ARmtBenchController* PC : Peers) if (!PC->bCompleted) return;
		if (RoundTrips.Num() != SeenEchoes.Num()) return;
		UE_LOG(LogTemp, Display, TEXT("RMT_BENCH_DRAIN phase=%d timed_echoes=%d expected=%d drain_ms=%.3f"),
			Phase, TimedEchoes, SeenEchoes.Num(), (Now - DrainStarted) * 1000.);
		Save(Csv, Prefix() + Distribution(RoundTrips) + TEXT(",") + MetricsRow + TEXT("\n"), true);
		UE_LOG(LogTemp, Display, TEXT("RMT_BENCH_STAGE_PASS phase=%d actors=%d echoes=%d"), Phase, Count, RoundTrips.Num());
		ServerSetup();
		return;
	}

	// One real-time update at most per tick. No per-update lockstep or fixed timestep.
	const int32 Published = State == EState::Warming ? Step : Step - Warmup;
	if (Now - Start < double(Published) / Hz) return;
	if (State == EState::Warming && Step == Warmup)
	{
		Start = Now;
		Metrics.Start();
		State = EState::Measuring;
	}
	if (Step == Warmup + Steps)
	{
		double BeginSeconds = 0, EndSeconds = 0;
		MetricsRow = Metrics.Finish(BeginSeconds, EndSeconds);
		if (MetricsRow.IsEmpty()) { Fail(TEXT("No server timing data")); return; }
		DrainStarted = EndSeconds;
		TimedEchoes = RoundTrips.Num();
		State = EState::Draining;
		for (ARmtBenchController* PC : Peers) PC->Drain(Phase, BeginSeconds, EndSeconds);
		return;
	}
	++Step;
	EmitStep();
}
}

void ARmtBenchController::BeginPlay()
{
	Super::BeginPlay();
	if (!HasAuthority() && IsLocalController())
	{
		RmtBench::Configure(GetWorld(), false);
		FWorldDelegates::OnWorldTickEnd.AddUObject(this, &ARmtBenchController::RecordClientFrame);
	}
}

void ARmtBenchController::RecordClientFrame(UWorld* Current, ELevelTick, float)
{
	if (Current == GetWorld() && RmtBench::State == RmtBench::EState::Measuring)
	{
		FrameEnds.Add(FPlatformTime::Seconds());
	}
}

void ARmtBenchController::Prepare_Implementation(int32 InPhase, int32 NumActors)
{
	using namespace RmtBench;
	if (InPhase != Phase + 1 || !Loads.IsValidIndex(InPhase-1) || Loads[InPhase-1] != NumActors)
	{
		Fail(TEXT("Stage mismatch")); return;
	}
	Phase = InPhase;
	Count = NumActors;
	State = EState::Setup;
	ResetSamples();
	FrameEnds.Reset((Steps / Hz + 8) * (RmtUncapped() ? 256 : 60));
	Deadline = FPlatformTime::Seconds() + 3.0 * Steps / Hz + 320;
}

void ARmtBenchController::Drain_Implementation(int32 InPhase, double BeginSeconds, double EndSeconds)
{
	using namespace RmtBench;
	// All processes use the same host performance counter. The server sends
	// its exact window after timing stops, so RPC delays cannot shift this sample.
	if (InPhase != Phase || State != EState::Measuring || FrameEnds.IsEmpty() ||
		!(FrameEnds[0] < BeginSeconds && BeginSeconds < EndSeconds && EndSeconds <= FPlatformTime::Seconds()))
	{
		Fail(TEXT("Invalid client frame window")); return;
	}
	const int32 Frames = Algo::LowerBound(FrameEnds, EndSeconds) - Algo::LowerBound(FrameEnds, BeginSeconds);
	if (Frames <= 0) { Fail(TEXT("No client frames in server window")); return; }
	const double Elapsed = EndSeconds - BeginSeconds;
	MetricsRow = FString::Printf(TEXT("%.6f,%d,%.6f"), Elapsed, Frames, Frames / Elapsed);
	State = EState::Draining;
}

void ARmtBenchController::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (HasAuthority() || !IsLocalController() || !HasActorBegunPlay()) return;
	using namespace RmtBench;
	Poll();
	if (bFailed) return;
	if (ResumeDeliveryAt > 0 && FPlatformTime::Seconds() >= ResumeDeliveryAt)
	{
		SetTransportSimulation(EServerExecCmdType::Exec_NetLoss, 0);
		ResumeDeliveryAt = 0.0;
		UE_LOG(LogTemp, Display, TEXT("RMT_RECOVERY_LOSS_END phase=%d"), Phase);
	}
	if (State == EState::Joining)
	{
		if (bWorkers && (!FTsRep::IsValid() || !FTsRep::Thread()[ERepFun_Main]->GetActiveWireSessionId())) return;
		FParse::Value(FCommandLine::Get(), TEXT("RmtClientIndex="), ClientIndex);
		State = EState::Warming;
		Ready(0, ClientIndex);
		return;
	}
	if (State != EState::Setup && State != EState::Draining) return;
	const bool bDraining = State == EState::Draining;
	if (bDraining && Events.Num() != SeenEvents.Num()) return;
	const int32 Expected = bDraining ? Warmup + Steps : 0;
	if (bWorkers ? !AllFieldsReady<ARmtWorkerLoad>(this, Expected) : !AllFieldsReady<ARmtNativeLoad>(this, Expected)) return;
	if (!bDraining)
	{
		State = EState::Measuring;
		Ready(Phase, ClientIndex);
		return;
	}
	if (Properties.IsEmpty()) { Fail(TEXT("No property notifications")); return; }
	if (bLossBurst || LagMs)
	{
		if (ResumeDeliveryAt > 0 || Events.IsEmpty()) { Fail(TEXT("Incomplete recovery exercise")); return; }
		float Minimum = Events[0];
		for (float Latency : Events) Minimum = FMath::Min(Minimum, Latency);
		if (Minimum + 0.01f < LagMs)
		{
			Fail(FString::Printf(TEXT("Observed RPC latency %.3f ms below requested %d ms"), Minimum, LagMs));
			return;
		}
		UE_LOG(LogTemp, Display, TEXT("RMT_RECOVERY_DELIVERED phase=%d events=%d minimum_rpc_ms=%.3f"), Phase, Events.Num(), Minimum);
	}
	Save(Csv, Prefix() + Distribution(Properties) + TEXT(",") + Distribution(Events) + TEXT(",") + MetricsRow + TEXT("\n"), true);
	State = EState::Finished;
	Completed(Phase);
}

void ARmtBenchController::Ready_Implementation(int32 InPhase, int32 Index)
{
	using namespace RmtBench;
	if (InPhase != Phase || Index < 1 || Index > Clients || bReady || (ClientIndex && ClientIndex != Index))
	{
		Fail(TEXT("Invalid peer or duplicate ready")); return;
	}
	for (const ARmtBenchController* PC : Peers)
	{
		if (PC != this && PC->ClientIndex == Index) { Fail(TEXT("Duplicate client index")); return; }
	}
	ClientIndex = Index;
	bReady = true;
}

void ARmtBenchController::Completed_Implementation(int32 InPhase)
{
	if (InPhase != RmtBench::Phase || bCompleted) RmtBench::Fail(TEXT("Invalid completion"));
	bCompleted = true;
}

ARmtBenchGameMode::ARmtBenchGameMode()
{
	PlayerControllerClass = ARmtBenchController::StaticClass();
	DefaultPawnClass = ASpectatorPawn::StaticClass();
	PrimaryActorTick.bCanEverTick = true;
}
void ARmtBenchGameMode::BeginPlay()
{
	Super::BeginPlay();
	RmtBench::Configure(GetWorld(), true);
}
void ARmtBenchGameMode::PostLogin(APlayerController* NewPlayer)
{
	Super::PostLogin(NewPlayer);
	if (RmtBench::Peers.Num() >= RmtBench::Clients)
	{
		RmtBench::Fail(TEXT("Unexpected extra benchmark client"));
		return;
	}
	RmtBench::Peers.Add(CastChecked<ARmtBenchController>(NewPlayer));
}
void ARmtBenchGameMode::Logout(AController* Exiting)
{
	if (ARmtBenchController* Peer = Cast<ARmtBenchController>(Exiting))
	{
		if (RmtBench::Peers.RemoveSingle(Peer) && RmtBench::State != RmtBench::EState::Finished)
		{
			RmtBench::Fail(FString::Printf(TEXT("Client %d disconnected before completion"), Peer->ClientIndex));
		}
	}
	Super::Logout(Exiting);
}
void ARmtBenchGameMode::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	RmtBench::ServerTick(GetWorld());
}
