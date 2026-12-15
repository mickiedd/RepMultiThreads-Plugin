// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "RmtBenchMetrics.h"

#include "Algo/Accumulate.h"
#include "Engine/NetConnection.h"
#include "Engine/NetDriver.h"
#include "Engine/World.h"
#include "GameNetDriver.h"
#include "HAL/PlatformTime.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "RmtBenchmarkCounters.h"
#include "TsRep.h"
#include "TsRepThread.h"
#include <atomic>

#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#endif

struct FRmtBenchMetrics::FState
{
	struct FSnapshot
	{
		double Seconds = 0;
		uint64 ProcessTime = 0, ThreadTime = 0;
		uint64 ProcessCycles = 0, ThreadCycles = 0;
		uint64 PrimaryBytes = 0, PrimaryPackets = 0;
		uint64 SecondaryBytes = 0, SecondaryPackets = 0;
		bool bWorkerDriver = false;
		uint64 WorkerNativePasses = 0;
		uint64 MainCycles = 0, PropertyCycles = 0, RpcCycles = 0, OtherWorkerCycles = 0;
	};
	FSnapshot Begin;
	TWeakObjectPtr<UWorld> World;
	int32 ConnectionCount = 0;
	std::atomic<uint64> Bytes{0}, Packets{0};
	bool bActive = false;
	int32 Frames = 0;
	uint32 FrameBeforeFlush = 0;
	uint64 NativePasses = 0;
	double WorldStart = 0, FlushStart = 0;
	TArray<double> WorldMs, FlushMs;

	bool Capture(FSnapshot& Out) const
	{
		check(IsInGameThread());
#if PLATFORM_WINDOWS && UE_BUILD_DEVELOPMENT
		const UNetDriver* Driver = World.IsValid() ? World->GetNetDriver() : nullptr;
		if (!Driver || Driver->ClientConnections.Num() != ConnectionCount) return false;
		for (UNetConnection* Conn : Driver->ClientConnections)
		{
			if (!IsValid(Conn) || !Conn->LowLevelSendDel.IsBoundToObject(this)) return false;
		}
		Out = FSnapshot{};
		Out.Seconds = FPlatformTime::Seconds();
		Out.PrimaryBytes = Bytes.load(std::memory_order_relaxed);
		Out.PrimaryPackets = Packets.load(std::memory_order_relaxed);
		Out.SecondaryBytes = FRmtBenchmarkCounters::GetSecondaryBytesSent();
		Out.SecondaryPackets = FRmtBenchmarkCounters::GetSecondaryPacketsSent();
		if (const UGameNetDriver* WorkerDriver = Cast<UGameNetDriver>(Driver))
		{
			Out.bWorkerDriver = true;
			Out.WorkerNativePasses = WorkerDriver->GetNativeReplicationPasses();
			// Two snapshots per phase, outside the per-frame hot path.
			for (const ETsRepFunType Type : {ERepFun_Main, ERepFun_Variables, ERepFun_RPCs, ERepFun_Profile,
				ERepFun_ObjPlayer_Tier1, ERepFun_ObjPlayer_Tier2, ERepFun_ObjPlayer_Tier3, ERepFun_ObjPlayer_TierMax})
			{
				const FTsRepRunnable* Worker = FTsRep::Thread()[Type];
				if (!Worker || !Worker->IsRunning()) return false;
				HANDLE Thread = ::OpenThread(THREAD_QUERY_LIMITED_INFORMATION, false, Worker->GetWorkerThreadId());
				if (!Thread) return false;
				uint64 Cycles = 0;
				const bool bRead = ::QueryThreadCycleTime(Thread, &Cycles) != 0;
				::CloseHandle(Thread);
				if (!bRead) return false;
				if (Type == ERepFun_Main) Out.MainCycles += Cycles;
				else if (Type == ERepFun_RPCs) Out.RpcCycles += Cycles;
				else if (Type == ERepFun_Profile || Type == ERepFun_Variables) Out.OtherWorkerCycles += Cycles;
				else Out.PropertyCycles += Cycles;
			}
		}
		auto Ticks = [](const FILETIME& Time) { return (uint64(Time.dwHighDateTime) << 32) | Time.dwLowDateTime; };
		FILETIME Creation, Exit, Kernel, User;
		if (!::GetProcessTimes(::GetCurrentProcess(), &Creation, &Exit, &Kernel, &User)) return false;
		Out.ProcessTime = Ticks(Kernel) + Ticks(User);
		if (!::GetThreadTimes(::GetCurrentThread(), &Creation, &Exit, &Kernel, &User)) return false;
		Out.ThreadTime = Ticks(Kernel) + Ticks(User);
		if (!::QueryProcessCycleTime(::GetCurrentProcess(), &Out.ProcessCycles) ||
			!::QueryThreadCycleTime(::GetCurrentThread(), &Out.ThreadCycles)) return false;
		return true;
#else
		return false;
#endif
	}

	// UIpConnection supplies the final payload length after packet handlers. Leave
	// both the packet and the send decision untouched, even for empty packets.
	void CountPrimary(void*, int32 Count, bool& bBlockSend)
	{
		if (Count > 0 && !bBlockSend)
		{
			Bytes.fetch_add(uint64(Count), std::memory_order_relaxed);
			Packets.fetch_add(1, std::memory_order_relaxed);
		}
	}

	void BeginWorld(UWorld* Current, ELevelTick, float)
	{
		if (bActive && Current == World.Get()) WorldStart = FPlatformTime::Seconds();
	}

	void EndWorld(UWorld* Current, ELevelTick, float)
	{
		if (!bActive || Current != World.Get()) return;
		++Frames;
		// Start() runs partway through a tick. Include that frame's flush, but
		// only time world ticks with both boundaries inside the window.
		if (WorldStart > 0) WorldMs.Add((FPlatformTime::Seconds() - WorldStart) * 1000.);
		WorldStart = 0;
	}

	void BeginFlush(float)
	{
		if (!bActive) return;
		// UE also bumps ReplicationFrame when an RPC first opens a channel.
		// Sample only the flush so gameplay RPCs outside it cannot add passes.
		const UNetDriver* Driver = World.IsValid() ? World->GetNetDriver() : nullptr;
		if (!Driver) return;
		FrameBeforeFlush = Driver->ReplicationFrame;
		FlushStart = FPlatformTime::Seconds();
	}

	void EndFlush()
	{
		if (!bActive || FlushStart <= 0) return;
		const double ElapsedMs = (FPlatformTime::Seconds() - FlushStart) * 1000.;
		FlushStart = 0;
		const UNetDriver* Driver = World.IsValid() ? World->GetNetDriver() : nullptr;
		if (!Driver) return;
		NativePasses += Driver->ReplicationFrame - FrameBeforeFlush;
		FlushMs.Add(ElapsedMs);
	}
};

void FRmtBenchMetrics::Install(UWorld* World)
{
	check(IsInGameThread());
#if PLATFORM_WINDOWS && UE_BUILD_DEVELOPMENT
	UNetDriver* Driver = IsValid(World) ? World->GetNetDriver() : nullptr;
	if (State || !Driver || Driver->ClientConnections.IsEmpty() || !IsRunningDedicatedServer() ||
		!FParse::Param(FCommandLine::Get(), TEXT("RmtBenchmark")))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_BENCH_FAIL Install once on a connected dedicated server with -RmtBenchmark"));
		return;
	}
	// Preflight the entire set before taking any single-cast delegate.
	for (UNetConnection* Conn : Driver->ClientConnections)
	{
		if (!IsValid(Conn) || Conn->LowLevelSendDel.IsBound())
		{
			UE_LOG(LogTemp, Error, TEXT("RMT_BENCH_FAIL Invalid primary connection or LowLevelSendDel already bound"));
			return;
		}
	}
	State = MakeShared<FState>();
	State->World = World;
	State->ConnectionCount = Driver->ClientConnections.Num();
	// All bindings are weak so they expire even when the world shuts down first.
	const auto Listener = State.ToSharedRef();
	for (UNetConnection* Conn : Driver->ClientConnections)
	{
		Conn->LowLevelSendDel.BindSP(Listener, &FState::CountPrimary);
	}
	FWorldDelegates::OnWorldTickStart.AddSP(Listener, &FState::BeginWorld);
	FWorldDelegates::OnWorldTickEnd.AddSP(Listener, &FState::EndWorld);
	World->OnPreTickFlush().AddSP(Listener, &FState::BeginFlush);
	World->OnPostTickFlush().AddSP(Listener, &FState::EndFlush);
#else
	UE_LOG(LogTemp, Error, TEXT("RMT_BENCH_FAIL Counters require a Win64 Development build"));
#endif
}

void FRmtBenchMetrics::Start()
{
	if (!State || State->bActive)
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_BENCH_FAIL Metrics not installed or window already active"));
		return;
	}
	State->Frames = 0;
	State->NativePasses = 0;
	State->WorldStart = State->FlushStart = 0;
	State->WorldMs.Reset(2048);
	State->FlushMs.Reset(2048);
	State->bActive = State->Capture(State->Begin);
	if (!State->bActive)
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_BENCH_FAIL Start counters or primary send hooks unavailable"));
	}
}

FString FRmtBenchMetrics::Header()
{
	return TEXT("elapsed_s,frames,fps,world_mean_ms,world_p95_ms,flush_mean_ms,flush_p95_ms,process_cpu_pct,game_thread_cpu_pct,primary_bytes,primary_packets,secondary_bytes,secondary_packets,process_mcycles_s,game_thread_mcycles_s,native_passes,native_hz");
}

FString FRmtBenchMetrics::Finish(double& OutBeginSeconds, double& OutEndSeconds)
{
	FState::FSnapshot End;
	if (!State || !State->bActive || !State->Capture(End))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_BENCH_FAIL No active window or end counters unavailable"));
		return {};
	}
	State->bActive = false;
	const auto& Begin = State->Begin;
	const double Seconds = End.Seconds - Begin.Seconds;
	if (Seconds <= 0 || State->WorldMs.IsEmpty() || State->FlushMs.Num() != State->Frames ||
		End.PrimaryPackets == Begin.PrimaryPackets)
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_BENCH_FAIL Incomplete world, flush, or primary traffic measurements"));
		return {};
	}
	const uint64 NativePasses = State->NativePasses;
	const double NativeHz = NativePasses / Seconds;
	const uint64 ExpectedPasses = End.bWorkerDriver
		? End.WorkerNativePasses - Begin.WorkerNativePasses : uint64(State->Frames);
	const double RateTolerance = FMath::Max(0.2, 1.0 / FMath::Max(1.0, FMath::RoundToDouble(Seconds)));
	if (Begin.bWorkerDriver != End.bWorkerDriver || NativePasses != ExpectedPasses ||
		(End.bWorkerDriver && FMath::Abs(NativeHz - 1.0) > RateTolerance))
	{
		UE_LOG(LogTemp, Error, TEXT("RMT_BENCH_FAIL Native replication workers=%d measured=%llu expected=%llu hz=%.4f frames=%d elapsed=%.6f"),
			End.bWorkerDriver, NativePasses, ExpectedPasses, NativeHz, State->Frames, Seconds);
		return {};
	}
	if (End.bWorkerDriver)
	{
		const double Unit = Seconds * 1.e6;
		UE_LOG(LogTemp, Display, TEXT("RMT_BENCH_MCYCLES_S main=%.3f properties=%.3f rpc=%.3f variables_profile=%.3f"),
			(End.MainCycles - Begin.MainCycles) / Unit, (End.PropertyCycles - Begin.PropertyCycles) / Unit,
			(End.RpcCycles - Begin.RpcCycles) / Unit, (End.OtherWorkerCycles - Begin.OtherWorkerCycles) / Unit);
	}
	auto Summary = [](TArray<double>& Samples)
	{
		Samples.Sort();
		const double Mean = Algo::Accumulate(Samples, 0.) / Samples.Num();
		return FString::Printf(TEXT("%.6f,%.6f"), Mean, Samples[FMath::CeilToInt(0.95 * Samples.Num()) - 1]);
	};
	// Win32 FILETIME counts 100 ns units. One saturated logical CPU is 100%.
	const double Scale = 100. / (Seconds * 10000000.);
	OutBeginSeconds = Begin.Seconds;
	OutEndSeconds = End.Seconds;
	return FString::Printf(TEXT("%.6f,%d,%.6f,%s,%s,%.4f,%.4f,%llu,%llu,%llu,%llu,%.3f,%.3f,%llu,%.6f"),
		Seconds, State->Frames, State->Frames / Seconds, *Summary(State->WorldMs), *Summary(State->FlushMs),
		(End.ProcessTime - Begin.ProcessTime) * Scale, (End.ThreadTime - Begin.ThreadTime) * Scale,
		End.PrimaryBytes - Begin.PrimaryBytes, End.PrimaryPackets - Begin.PrimaryPackets,
		End.SecondaryBytes - Begin.SecondaryBytes, End.SecondaryPackets - Begin.SecondaryPackets,
		(End.ProcessCycles - Begin.ProcessCycles) / (Seconds * 1.e6),
		(End.ThreadCycles - Begin.ThreadCycles) / (Seconds * 1.e6),
		NativePasses, NativeHz);
}
