#include "RmtBenchMetrics.h"

#include "Algo/Accumulate.h"
#include "Engine/NetConnection.h"
#include "Engine/NetDriver.h"
#include "Engine/World.h"
#include "HAL/PlatformTime.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"
#include "RmtBenchmarkCounters.h"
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
	};
	FSnapshot Begin;
	TWeakObjectPtr<UWorld> World;
	int32 ConnectionCount = 0;
	std::atomic<uint64> Bytes{0}, Packets{0};
	bool bActive = false;
	int32 Frames = 0;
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
		Out.Seconds = FPlatformTime::Seconds();
		Out.PrimaryBytes = Bytes.load(std::memory_order_relaxed);
		Out.PrimaryPackets = Packets.load(std::memory_order_relaxed);
		Out.SecondaryBytes = FRmtBenchmarkCounters::GetSecondaryBytesSent();
		Out.SecondaryPackets = FRmtBenchmarkCounters::GetSecondaryPacketsSent();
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
		if (bActive) FlushStart = FPlatformTime::Seconds();
	}

	void EndFlush()
	{
		if (bActive && FlushStart > 0) FlushMs.Add((FPlatformTime::Seconds() - FlushStart) * 1000.);
		FlushStart = 0;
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
	return TEXT("elapsed_s,frames,fps,world_mean_ms,world_p95_ms,flush_mean_ms,flush_p95_ms,process_cpu_pct,game_thread_cpu_pct,primary_bytes,primary_packets,secondary_bytes,secondary_packets,process_mcycles_s,game_thread_mcycles_s");
}

FString FRmtBenchMetrics::Finish()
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
	auto Summary = [](TArray<double>& Samples)
	{
		Samples.Sort();
		const double Mean = Algo::Accumulate(Samples, 0.) / Samples.Num();
		return FString::Printf(TEXT("%.6f,%.6f"), Mean, Samples[FMath::CeilToInt(0.95 * Samples.Num()) - 1]);
	};
	// Win32 FILETIME counts 100 ns units. One saturated logical CPU is 100%.
	const double Scale = 100. / (Seconds * 10000000.);
	return FString::Printf(TEXT("%.6f,%d,%.3f,%s,%s,%.4f,%.4f,%llu,%llu,%llu,%llu,%.3f,%.3f"),
		Seconds, State->Frames, State->Frames / Seconds, *Summary(State->WorldMs), *Summary(State->FlushMs),
		(End.ProcessTime - Begin.ProcessTime) * Scale, (End.ThreadTime - Begin.ThreadTime) * Scale,
		End.PrimaryBytes - Begin.PrimaryBytes, End.PrimaryPackets - Begin.PrimaryPackets,
		End.SecondaryBytes - Begin.SecondaryBytes, End.SecondaryPackets - Begin.SecondaryPackets,
		(End.ProcessCycles - Begin.ProcessCycles) / (Seconds * 1.e6),
		(End.ThreadCycles - Begin.ThreadCycles) / (Seconds * 1.e6));
}
