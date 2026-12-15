// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRep.h"
#include "TsRepThread.h"
#include "RepUtils.h"
#include "TsRepWireCompat.h"
#include "TsRepClientWire.h"
#include "GameNetDriver.h"
#include "Async/Async.h"
#include "HAL/ThreadManager.h"

DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("NumReliableGapAbandoned"), STAT_NumReliableGapAbandoned, STATGROUP_TsRepThread);
DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("NumReliableGapDropped"), STAT_NumReliableGapDropped, STATGROUP_TsRepThread);

static float GIncompleteReliableResendThrottleSeconds = 10.0f;
static FAutoConsoleVariableRef CVarIncompleteReliableResendThrottleSeconds(
	TEXT("tsrep.IncompleteReliableResendThrottleSeconds"),
	GIncompleteReliableResendThrottleSeconds,
	TEXT("Minimum seconds between reliable-property resend requests for the same client NetGUID. Default 10.0 to match the server object-resend cache."));

float GHandshakeFinishRetryDelay = 0.01f;
FAutoConsoleVariableRef CVarHandshakeFinishRetryDelay(
	TEXT("tsrep.HandshakeFinishRetryDelay"),
	GHandshakeFinishRetryDelay,
	TEXT("Time in seconds to wait after handshake finishes before retrying missing packets.")
);

int32 GRawDataMissingCountLimitation = 2000;
FAutoConsoleVariableRef CVarRawDataMissingCountLimitation(
	TEXT("tsrep.RawDataMissingCountLimitation"),
	GRawDataMissingCountLimitation,
	TEXT("Will give up to Send Raw Data to Player the Missing Count Exceed this Value.")
	TEXT(" Was 250; raised to 2000 because a 251-packet gap (just over the old limit) triggered a full")
	TEXT(" connection RESET instead of a resend -- the destructive rebind loop. The actual resend is")
	TEXT(" already bounded by the raw-data cache (GBunchPacketIDListNumLimitation, default 1000): packets")
	TEXT(" outside the cache are skipped gracefully, so a higher limit only converts resets into bounded")
	TEXT(" partial resends. Observed session gaps were 251-1222.")
);

int32 GBunchPacketIDListNumLimitation = 2000;
FAutoConsoleVariableRef CVarCBunchPacketIDListNumLimitation(
	TEXT("tsrep.BunchPacketIDListNumLimitation"),
	GBunchPacketIDListNumLimitation,
	TEXT("Only Caching 2000 latest BunchPacketIDs.")
);

int32 GReceivedPacketHistory = 0;
FAutoConsoleVariableRef CVarReceivedPacketHistory(
	TEXT("tsrep.ReceivedPacketHistory"),
	GReceivedPacketHistory,
	TEXT("Client historical missing-packet detector: 0=legacy arrival-order behavior (default), ")
	TEXT("1=check bounded received-packet evidence with serial-cycle keys before requesting a resend. ")
	TEXT("Assumes advancing steps and reorder age below half the valid 1..65534 cycle. Set before a ")
	TEXT("fresh client session; changing this mode during a session is not supported for A/B comparison.")
);

static int32 GetSafeBunchPacketIDListNumLimitation()
{
	constexpr int32 kMinPacketIDCacheSize = 2;
	return FMath::Max(GBunchPacketIDListNumLimitation, kMinPacketIDCacheSize);
}

int32 GPacketDiscontinuityCheckWindow = 10;
FAutoConsoleVariableRef CVarPacketDiscontinuityCheckWindow(
	TEXT("tsrep.PacketDiscontinuityCheckWindow"),
	GPacketDiscontinuityCheckWindow,
	TEXT("Number of recent packets to check for discontinuities (default: 10).")
);

float GMissingDividedPacketThrottleTime = 10.0f;
FAutoConsoleVariableRef CVarMissingDividedPacketThrottleTime(
	TEXT("tsrep.MissingDividedPacketThrottleTime"),
	GMissingDividedPacketThrottleTime,
	TEXT("Minimum time interval (in seconds) between resend requests for the same missing divided packet ID to prevent frequent resending.")
);


float GDividedMissingResendDelay = 1.0f;
FAutoConsoleVariableRef CVarDividedMissingResendDelay(
	TEXT("tsrep.DividedMissingResendDelay"),
	GDividedMissingResendDelay,
	TEXT("Delay in seconds before actually resending missing divided packets after receiving Msg_DividedPacketIDMissing (default: 1.0s).")
);

float GRawMissingResendDelay = 0.2f;
FAutoConsoleVariableRef CVarRawMissingResendDelay(
	TEXT("tsrep.RawMissingResendDelay"),
	GRawMissingResendDelay,
	TEXT("Delay in seconds before actually resending missing raw packets after receiving Msg_RawDataPacketIDMissingCheck (default: 0.2s). Was 1.0s; lowered because a 1s defer let the reliable-stream gap grow toward the RawDataMissingCountLimitation reset on LAN.")
);

// Successful-send caps supplement the shared lookup budget. A continuation snapshots the
// requested end and advances on cache hits and misses, so an evicted prefix cannot starve the
// retained suffix. Resume after RawMissingResendDelay without revisiting attempted IDs.
// <=0 disables only this success cap; RecoveryDrainWork and RecoveryPeerWork still apply.
int32 GRawResendPerDrainCap = 128;
FAutoConsoleVariableRef CVarRawResendPerDrainCap(
	TEXT("tsrep.RawResendPerDrainCap"),
	GRawResendPerDrainCap,
	TEXT("Max successful raw-data resends expanded per player per deferred-drain (fairness cap).")
	TEXT(" Unattempted IDs resume from a saved cursor after RawMissingResendDelay; attempted IDs")
	TEXT(" are not repeated by that continuation. Cache misses consume the shared lookup budget.")
	TEXT(" <=0 disables this success cap only. Default: 128.")
);

// Same fairness cap for the divided-packet resend path. Divided packets are large (~full buffer)
// and resent via direct ServerSend on the owning thread, so fewer per drain is appropriate.
// <=0 disables this success cap only; shared work limits remain active.
int32 GDividedResendPerDrainCap = 16;
FAutoConsoleVariableRef CVarDividedResendPerDrainCap(
	TEXT("tsrep.DividedResendPerDrainCap"),
	GDividedResendPerDrainCap,
	TEXT("Max successful divided-packet resends sent per player per deferred-drain (fairness cap).")
	TEXT(" Unattempted IDs resume from a saved cursor after DividedMissingResendDelay.")
	TEXT(" <=0 disables this success cap only; shared lookup limits remain active. Default: 16.")
);

// Caps the pre-check fetch loop in HandleRawDataPacketIDMissingCheck. That loop fetches every
// packet in the missing range (up to GRawDataMissingCountLimitation) solely to detect a
// retry-limit-exceeded packet early; under heavy loss it ran thousands of fetches per report on
// the receive thread. The deferred-execute path already re-validates the retry limit per packet,
// so capping the pre-check only defers the (rare) retry-limit reset to execute time. The
// count-limit reset (which does NOT need a fetch) is unaffected. <=0 disables (legacy full
// pre-check).
int32 GMissingReportPreCheckCap = 64;
FAutoConsoleVariableRef CVarMissingReportPreCheckCap(
	TEXT("tsrep.MissingReportPreCheckCap"),
	GMissingReportPreCheckCap,
	TEXT("Max packets fetched in the missing-report pre-check loop (receive-thread fairness).")
	TEXT(" The deferred-execute path re-validates the retry limit, so capping only defers the")
	TEXT(" retry-limit reset to execute time; the count-limit reset is unaffected. Clamped to 1..128.")
	TEXT(" Default: 64. Missing ranges are counted without allocating the entire interval.")
);

// Ignore a missing-packet report if the server sent this player a packet less than this
// many seconds ago. The packet may still be in transit.
//
// NOTE: default lowered 1.0 -> 0.0 (disabled). The guard is keyed on the PLAYER's last-send time, not
// the missing packet's send time, so under continuous traffic (server sends every frame ~16ms) the
// "last send < N ago" condition is ALWAYS true and the guard drops ~97% of missing reports (measured
// 47,547 ignores vs 1,138 accepted over one session), starving reliable-stream recovery and causing
// the client freeze + 10s rebind loop. Burst protection is already handled by the per-player
// DeferredRawResendMap which coalesces duplicate reports into one deferred resend (earliest MissingID),
// so this guard is redundant for burst avoidance. Keep 0 unless a per-PACKET send-time tracker is
// added (the actually correct fix).
float GRawMissingIgnoreIfRecentSendSeconds = 0.0f;
FAutoConsoleVariableRef CVarRawMissingIgnoreIfRecentSend(
	TEXT("tsrep.RawMissingIgnoreIfRecentSendSeconds"),
	GRawMissingIgnoreIfRecentSendSeconds,
	TEXT("If the server sent a packet to this player less than N seconds ago, ignore the missing-packet report (default: 0.0 = disabled; was 1.0s). NOTE: keyed on the player's last-send time, so any N > inter-frame interval blocks nearly all reports under continuous traffic. The per-player DeferredRawResendMap coalesces duplicates, so disabling does not cause a resend burst.")
);

int32 GPacketDiscontinuityRecentLogCount = 3;
FAutoConsoleVariableRef CVarPacketDiscontinuityRecentLogCount(
	TEXT("tsrep.PacketDiscontinuityRecentLogCount"),
	GPacketDiscontinuityRecentLogCount,
	TEXT("Number of most recent discontinuities to log (default: 3).")
);

int32 GPacketSequenceOverflowThreshold = 32768;
FAutoConsoleVariableRef CVarPacketSequenceOverflowThreshold(
	TEXT("tsrep.PacketSequenceOverflowThreshold"),
	GPacketSequenceOverflowThreshold,
	TEXT("Half of uint16 range - used to detect overflow vs discontinuity (default: 32768).")
);

int32 GLargePacketGapThreshold = 50;
FAutoConsoleVariableRef CVarLargePacketGapThreshold(
	TEXT("tsrep.LargePacketGapThreshold"),
	GLargePacketGapThreshold,
	TEXT("Threshold for a large reliable-stream gap; large gaps may advance recovery and, when tsrep.KickOnLargeRawPacketGap is enabled, close the player connection (default: 50).")
);

bool GKickOnLargeRawPacketGap = true;
FAutoConsoleVariableRef CVarKickOnLargeRawPacketGap(
	TEXT("tsrep.KickOnLargeRawPacketGap"),
	GKickOnLargeRawPacketGap,
	TEXT("Enable the large raw reliable-stream gap kick policy. Default: 1.")
);

int32 GLargeRawGapKickReportCount = 3;
FAutoConsoleVariableRef CVarLargeRawGapKickReportCount(
        TEXT("tsrep.LargeRawGapKickReportCount"),
        GLargeRawGapKickReportCount,
        TEXT("Number of consecutive large raw-gap reports with no recovery progress required before kicking; default: 3. A severe gap can bypass this with tsrep.LargeRawGapImmediateKickThreshold.")
);

int32 GLargeRawGapImmediateKickThreshold = 200;
FAutoConsoleVariableRef CVarLargeRawGapImmediateKickThreshold(
	TEXT("tsrep.LargeRawGapImmediateKickThreshold"),
	GLargeRawGapImmediateKickThreshold,
	TEXT("Immediate kick threshold for an unrecoverable raw reliable-stream gap; default: 200. Set <=0 to disable the immediate path.")
);

float GLargeRawGapObservationWindowSeconds = 2.0f;
FAutoConsoleVariableRef CVarLargeRawGapObservationWindowSeconds(
	TEXT("tsrep.LargeRawGapObservationWindowSeconds"),
	GLargeRawGapObservationWindowSeconds,
	TEXT("Maximum seconds between large-gap reports for them to count as consecutive; default: 2.0.")
);

int32 GSignificantGapLogThreshold = 5;
FAutoConsoleVariableRef CVarSignificantGapLogThreshold(
	TEXT("tsrep.SignificantGapLogThreshold"),
	GSignificantGapLogThreshold,
	TEXT("Minimum gap size to log as a significant discontinuity warning (default: 5).")
);

// Out-of-order tolerance: packets with a backward gap within this value are minor
// reordering. Drop them instead of adding them to the discontinuity cache, or a small
// 1-to-N reorder could look like a 65535-sized gap.
int32 GOutOfOrderToleranceWindow = 3;
FAutoConsoleVariableRef CVarOutOfOrderToleranceWindow(
	TEXT("tsrep.OutOfOrderToleranceWindow"),
	GOutOfOrderToleranceWindow,
	TEXT("Backward gap tolerance: out-of-order packets with backward gap <= this value are silently dropped from the discontinuity cache instead of being added (prevents false large-gap detection). Default: 3.")
);

// Per-advance cap for the packet-missing-rate accounting. A single forward jump larger
// than this many slots is clamped before being folded into Expected/Missing slot counts,
// so one outlier (e.g. a long stall, a teleport-triggered bulk resend, or a deadlock-
// prevention forced advance) cannot dominate the long-run rate. The packet is still
// fully processed for resend logic; only the *rate* contribution is clamped. <=0 disables.
// Raised 256 -> 1024 (2026-07-23): live captures show genuine reordering / resend bursts
// spanning several hundred packet slots (backward gaps of 240+ observed on the second UDP
// channel). At 256 those bursts were clamped and their leading slots credited back only up
// to the clamp, leaving a large "long-reorder tail" scored as permanent loss (~44% reported
// on a lossless LAN). 1024 lets the metric both count and credit-back that tail. This value
// bounds a SINGLE advance's contribution to the rate AND the number of slots tracked for
// credit-back per jump; it still clamps true outliers (stream restarts) so one advance cannot
// dominate the long-run rate. Purely a metric knob — no effect on resend/cache-gating.
int32 GMissingRateMaxCountableGap = 1024;
FAutoConsoleVariableRef CVarMissingRateMaxCountableGap(
	TEXT("tsrep.MissingRateMaxCountableGap"),
	GMissingRateMaxCountableGap,
	TEXT("Max packet slots a single forward advance may contribute to the missing-rate metric AND track for credit-back (clamps outliers). <=0 disables clamping. Default: 1024.")
);

// Upper bound on how many not-yet-arrived packet slots the missing-rate accounting will
// track for credit-back. On a heavily-reordering channel a slot booked as "missing" on a
// forward jump is credited back when it finally arrives, turning the metric from
// "arrived-late == lost forever" into "truly-never-arrived". This caps the memory of that
// tracking set: when it overflows we drop the oldest tracked slot (leaving it counted as
// missing — the conservative direction). <=0 disables credit-back entirely (legacy
// forward-only behavior). Default 4096 covers realistic reorder/resend windows with a
// trivial footprint (~a few KB) and never influences resend logic.
int32 GMissingRatePendingSlotCap = 4096;
FAutoConsoleVariableRef CVarMissingRatePendingSlotCap(
	TEXT("tsrep.MissingRatePendingSlotCap"),
	GMissingRatePendingSlotCap,
	TEXT("Max not-yet-arrived packet slots tracked for missing-rate credit-back. <=0 disables credit-back (legacy behavior). Default: 4096.")
);

// Sliding-window size (in packet IDs) for the real-time loss gauge
// (FMissingPacketDetector::RealTimeLossBitmap). Must be a power of two so the bitmap index is a
// cheap `ID & (W-1)`; the code rounds down to the largest power of two <= the configured value.
// The gauge reports loss over the last W received-range packet IDs: late/out-of-order packets
// within the window set their bit (reducing loss), genuinely-lost slots stay unset, and in-flight
// packets (ahead of the high-water-mark) are excluded. W=8192 -> 1 KB bitmap per client. Larger W
// smooths the gauge but reports loss older. <=0 disables the gauge (GetRealTimeLossPercent -> 0).
int32 GMissingRateWindowSlots = 8192;
FAutoConsoleVariableRef CVarMissingRateWindowSlots(
	TEXT("tsrep.MissingRateWindowSlots"),
	GMissingRateWindowSlots,
	TEXT("Sliding-window size (packet IDs) for the real-time loss gauge. Power of two recommended (rounded down). <=0 disables. Default: 8192.")
);

extern float GSendMissingPacketIdDeltaSeconds;
extern int32 GRawDataMissingRetryCountLimitation;

// [ReliabilityCostProfile] Gate for the reliability-path CPU cost measurement (defined in
// TsRepThread_Server.cpp alongside the other profiler CVars). See tsrep.ReliabilityCostProfile.Enable.
extern int32 GReliabilityCostProfileEnable;
extern float GReliabilityCostProfileLogIntervalSeconds;

// Grace period before proactive periodic/historical missing checks after login. A directly
// observed forward gap bypasses this gate: receiving the later reliable packet proves the
// transport is ready, and suppressing that NAK can deadlock forever when no further packet arrives.
float GFirstMissingCheckDelaySeconds = 2.0f;
FAutoConsoleVariableRef CVarFirstMissingCheckDelaySeconds(
	TEXT("tsrep.FirstMissingCheckDelaySeconds"),
	GFirstMissingCheckDelaySeconds,
	TEXT("Seconds to wait after the client reliable stream starts before proactive periodic or "
	     "historical missing checks. Directly observed forward gaps send a reactive NAK immediately. "
	     "Default: 2.")
);

// Deadlock-prevention give-up timeout. When a missing-packet gap has persisted (the lowest
// missing PacketID has not advanced) for longer than this, the MissingDetector declares it a
// deadlock: it advances the expected-packet cache past the gap (accepting permanent loss of those
// packets) and resets LastReportedMissingID so subsequent packets can resume. This is the client's
// escape hatch for a gap the server is not closing -- it is NOT a re-report cadence. Decoupled from
// tsrep.SendMissingPacketIdDeltaSeconds (previously DeadlockTimeout = delta * kDeadlockTimeoutMultiplier)
// so that tuning the re-report cadence does not also tighten the give-up window: those are
// independent concerns (cadence = how often we ask the server to resend; timeout = how long we wait
// before declaring the gap un-recoverable and moving on). Default 15s preserves the prior behavior
// at the old 5s cadence (5 * 3 = 15). <=0 falls back to the legacy proportional formula.
float GMissingPacketDeadlockTimeoutSeconds = 15.0f;
FAutoConsoleVariableRef CVarMissingPacketDeadlockTimeoutSeconds(
	TEXT("tsrep.MissingPacketDeadlockTimeoutSeconds"),
	GMissingPacketDeadlockTimeoutSeconds,
	TEXT("Client deadlock-prevention give-up timeout (seconds). When a missing-packet gap persists")
	TEXT(" (lowest missing PacketID does not advance) longer than this, the client advances its")
	TEXT(" expected-packet cache past the gap and resets tracking. Independent of the re-report")
	TEXT(" cadence (tsrep.SendMissingPacketIdDeltaSeconds). Default 15 (preserves prior 5s*3).")
	TEXT(" <=0 = legacy proportional (cadence * 3).")
);

// Interval in seconds for periodic reliability summary logs. Zero or negative disables
// them. Ten seconds is easy for dashboards and log searches; about six 250-byte lines
// per minute is negligible.
float GReliabilitySummaryLogIntervalSeconds = 10.0f;
FAutoConsoleVariableRef CVarReliabilitySummaryLogIntervalSeconds(
	TEXT("tsrep.ReliabilitySummaryLogIntervalSeconds"),
	GReliabilitySummaryLogIntervalSeconds,
	TEXT("Interval (seconds) for the periodic reliability summary Log line. <=0 disables.")
);

// Number of bytes per kilobyte for data size formatting
static constexpr double kBytesPerKilobyte = 1024.0;

// Maximum index for data size unit array (B, KB, MB, GB, TB)
static constexpr int32 kMaxDataSizeUnitIndex = 4;

// Multiplier for deadlock prevention timeout calculation
static constexpr float kDeadlockTimeoutMultiplier = 3.0f;

static double ResolveReliabilityNowSeconds(double NowSeconds)
{
	return NowSeconds >= 0.0 ? NowSeconds : FPlatformTime::Seconds();
}

// Helper function to format bytes into human readable format
FString FormatDataSize(uint64 Bytes)
{
	const char* Units[] = { "B", "KB", "MB", "GB", "TB" };
	int UnitIndex = 0;
	double Size = static_cast<double>(Bytes);

	while (Size >= kBytesPerKilobyte && UnitIndex < kMaxDataSizeUnitIndex)
	{
		Size /= kBytesPerKilobyte;
		++UnitIndex;
	}

	return FString::Printf(TEXT("%.2f %s"), Size, UTF8_TO_TCHAR(Units[UnitIndex]));
}

uint16 FPacketDiscontinuityDetector::PacketIDFromReceivedSequence(int64 Sequence)
{
	const int64 ZeroBasedID = (Sequence - 1) % ReceivedSequenceModulus;
	return static_cast<uint16>((ZeroBasedID + ReceivedSequenceModulus) % ReceivedSequenceModulus + 1);
}

int64 FPacketDiscontinuityDetector::ExtendReceivedPacketID(uint16 PacketID)
{
	if (PacketID == 0 || PacketID > ReceivedSequenceModulus)
	{
		return InvalidReceivedSequence;
	}
	if (ReceivedSequenceHighWater == InvalidReceivedSequence)
	{
		ReceivedSequenceHighWater = PacketID;
		return ReceivedSequenceHighWater;
	}

	int64 Delta = (static_cast<int64>(PacketID) - PacketIDFromReceivedSequence(ReceivedSequenceHighWater)
		+ ReceivedSequenceModulus) % ReceivedSequenceModulus;
	if (Delta == ReceivedSequenceHalfRange)
	{
		// Exact half-cycle progress has no unique serial direction. Do not let that
		// ambiguity make later packets borrow evidence from the preceding anchor.
		// Keep arrival entries as unknown separators; ordinary wraps never take this path.
		for (int64& Sequence : ReceivedPacketSequences)
		{
			Sequence = InvalidReceivedSequence;
		}
		ReceivedPacketCounts.Empty();
		LastRequestedSequence = InvalidReceivedSequence;
		PendingRequestSequence = InvalidReceivedSequence;
		LastRequestedPacketID = 0;
		LastRequestTime = 0.0;
		ReceivedSequenceHighWater = PacketID;
		return ReceivedSequenceHighWater;
	}
	if (Delta > ReceivedSequenceHalfRange)
	{
		Delta -= ReceivedSequenceModulus;
	}
	const int64 Sequence = ReceivedSequenceHighWater + Delta;
	ReceivedSequenceHighWater = FMath::Max(ReceivedSequenceHighWater, Sequence);
	return Sequence;
}

// Client Side.
void FPacketDiscontinuityDetector::AddPacket(uint16 PacketID)
{
	const int32 SafeCacheLimit = GetSafeBunchPacketIDListNumLimitation();
	const int64 ReceivedSequence = GReceivedPacketHistory != 0
		? ExtendReceivedPacketID(PacketID) : InvalidReceivedSequence;
	if (GReceivedPacketHistory != 0 && ReceivedSequence != InvalidReceivedSequence &&
		ReceivedSequence == LastRequestedSequence)
	{
		// Only a receipt from the requested cycle can complete this request.
		LastRequestedSequence = InvalidReceivedSequence;
		LastRequestedPacketID = 0;
	}

	// Don't add duplicate packets to avoid cache bloat
	if (PacketCache.Num() > 0 && PacketCache.Last() == PacketID &&
		(GReceivedPacketHistory == 0 || ReceivedPacketSequences.Last() == ReceivedSequence))
	{
		UE_LOG(LogTsRepThread, VeryVerbose, TEXT("[Reliability][DiscontinuityCache] Duplicate PacketID %d suppressed (cache size: %d)"),
			PacketID, PacketCache.Num());
		return;
	}

	// Maintain cache size limit
	if (PacketCache.Num() >= SafeCacheLimit)
	{
		const uint16 Evicted = PacketCache[0];
		// Sequential slide (evicted == PacketID - CacheLimit) is expected steady-state; only warn on skips
		const bool bIsSequentialSlide = (TsRepPacketSeq::Forward(Evicted, PacketID) == uint32(SafeCacheLimit));
		if (!bIsSequentialSlide)
		{
			UE_LOG(LogTsRepThread, Warning, TEXT("[Reliability][DiscontinuityCache] Cache at limit (%d, configured=%d), evicting non-sequential entry %d to make room for %d (gap=%d)"),
				SafeCacheLimit, GBunchPacketIDListNumLimitation, Evicted, PacketID, int32(TsRepPacketSeq::Forward(Evicted, PacketID)));
		}
		else
		{
			UE_LOG(LogTsRepThread, VeryVerbose, TEXT("[Reliability][DiscontinuityCache] Cache sliding: evicted %d, adding %d"),
				Evicted, PacketID);
		}
		if (GReceivedPacketHistory != 0)
		{
			RemoveCachedPacketPrefix(PacketCache.Num() - SafeCacheLimit + 1);
		}
		else
		{
			PacketCache.RemoveAt(0, 1, EAllowShrinking::No);
		}
	}
	PacketCache.Add(PacketID);
	if (GReceivedPacketHistory != 0)
	{
		ReceivedPacketSequences.Add(ReceivedSequence);
		if (ReceivedSequence != InvalidReceivedSequence)
		{
			++ReceivedPacketCounts.FindOrAdd(ReceivedSequence);
		}
	}
	UE_LOG(LogTsRepThread, VeryVerbose, TEXT("[Reliability][DiscontinuityCache] Added PacketID %d (cache size: %d / %d, configured=%d)"),
		PacketID, PacketCache.Num(), SafeCacheLimit, GBunchPacketIDListNumLimitation);
}

// Client Side.
FDiscontinuityResult FPacketDiscontinuityDetector::DetectDiscontinuities(uint16 CurrentPacketID)
{
	FDiscontinuityResult Result;
	uint16 FirstMissingPacketID = 0;
	int64 FirstMissingSequence = InvalidReceivedSequence;
	int64 FirstGapStart = InvalidReceivedSequence;
	int32 FirstGapSpan = 0;
	if (GReceivedPacketHistory != 0)
	{
		PendingRequestSequence = InvalidReceivedSequence;
	}

	if (PacketCache.Num() < 2)
	{
		UE_LOG(LogTsRepThread, VeryVerbose, TEXT("[Reliability][DiscontinuityDetector] Skipping scan - cache too small (%d entries, need >=2)"),
			PacketCache.Num());
		return Result; // Need at least 2 packets to detect discontinuity
	}

	UE_LOG(LogTsRepThread, Verbose, TEXT("[Reliability][DiscontinuityDetector] Scanning cache of %d entries (check window: last %d) for PacketID %d"),
		PacketCache.Num(), GPacketDiscontinuityCheckWindow, CurrentPacketID);

	// Only check the last few entries to avoid excessive logging for old discontinuities
	int32 StartIndex = FMath::Max(1, PacketCache.Num() - GPacketDiscontinuityCheckWindow);

	// Check for discontinuities in the cache
	for (int32 i = StartIndex; i < PacketCache.Num(); ++i)
	{
		uint16 Previous = PacketCache[i - 1];
		uint16 Current = PacketCache[i];

		const int64 PreviousSequence = GReceivedPacketHistory != 0
			? ReceivedPacketSequences[i - 1] : InvalidReceivedSequence;
		const int64 CurrentSequence = GReceivedPacketHistory != 0
			? ReceivedPacketSequences[i] : InvalidReceivedSequence;
		// Preserve the secondary detector's numeric-forward eligibility. The primary
		// detector remains responsible for a newly observed gap across numeric wrap.
		const bool bHasReceivedSequenceGap = Current > Previous && PreviousSequence != InvalidReceivedSequence &&
			CurrentSequence != InvalidReceivedSequence && CurrentSequence - PreviousSequence > 1 &&
			CurrentSequence - PreviousSequence < ReceivedSequenceHalfRange &&
			CurrentSequence - PreviousSequence < GPacketSequenceOverflowThreshold;
		if (GReceivedPacketHistory != 0 ? bHasReceivedSequenceGap : IsSequenceDiscontinuous(Previous, Current))
		{
			// Arrival order alone cannot prove loss: retransmitted or reordered packets
			// may surround IDs that were received earlier. Only request an ID absent
			// from the retained evidence. This search stops after at most one more probe
			// than the number of distinct IDs in the bounded cache.
			uint16 MissingPacketID = static_cast<uint16>(Previous + 1);
			int64 MissingSequence = InvalidReceivedSequence;
			if (GReceivedPacketHistory != 0)
			{
				MissingSequence = PreviousSequence + 1;
				while (MissingSequence < CurrentSequence && ReceivedPacketCounts.Contains(MissingSequence))
				{
					++MissingSequence;
				}
				// Older candidates no longer have an unambiguous wire representation.
				// A nearby pre-wrap hole is still in range and retains its exact old key.
				if (MissingSequence >= CurrentSequence ||
					ReceivedSequenceHighWater - MissingSequence >= ReceivedSequenceHalfRange)
				{
					continue;
				}
				MissingPacketID = PacketIDFromReceivedSequence(MissingSequence);
			}

			Result.bFoundDiscontinuity = true;
			Result.TotalGaps++;

			if (Result.FirstDiscontinuityIndex == -1)
			{
				Result.FirstDiscontinuityIndex = i;
				Result.LastValidPacketID = GReceivedPacketHistory != 0
					? PacketIDFromReceivedSequence(MissingSequence - 1) : static_cast<uint16>(MissingPacketID - 1);
				FirstMissingPacketID = MissingPacketID;
				FirstMissingSequence = MissingSequence;
				FirstGapStart = PreviousSequence;
				// Keep the original gap's significance while its prefix is recovered.
				// Even its final missing ID must remain eligible for historical recovery.
				FirstGapSpan = GReceivedPacketHistory != 0
					? static_cast<int32>(CurrentSequence - PreviousSequence - 1)
					: static_cast<int32>(Current) - Previous - 1;
			}

			// Only log discontinuities for recent packets to reduce noise
			if (i >= PacketCache.Num() - GPacketDiscontinuityRecentLogCount)
			{
				LogDiscontinuity(Previous, Current, i - 1, i, CurrentPacketID);
			}
		}
	}

	// Determine if we should request missing packets from server
	if (Result.bFoundDiscontinuity && Result.FirstDiscontinuityIndex > 0)
	{
		if (GReceivedPacketHistory != 0)
		{
			// A small initial hole can become significant as the stream advances.
			// Measure from its original predecessor, not its partially recovered prefix,
			// and ignore old/reordered IDs beyond the serial-forward half range. This
			// bounded suffix scan also handles a retained pre-wrap gap followed by 1.
			for (int32 Index = Result.FirstDiscontinuityIndex; Index < PacketCache.Num(); ++Index)
			{
				const int64 Sequence = ReceivedPacketSequences[Index];
				if (Sequence == InvalidReceivedSequence)
				{
					continue;
				}
				const int64 ForwardDistance = Sequence - FirstGapStart;
				if (ForwardDistance > 0 && ForwardDistance < ReceivedSequenceHalfRange &&
					ForwardDistance < GPacketSequenceOverflowThreshold)
				{
					FirstGapSpan = FMath::Max(FirstGapSpan, static_cast<int32>(ForwardDistance) - 1);
				}
			}
		}
		const int32 GapSize = GReceivedPacketHistory != 0
			? FirstGapSpan
			: ((CurrentPacketID > Result.LastValidPacketID)
				? (CurrentPacketID - Result.LastValidPacketID - 1)
				: (TNumericLimits<uint16>::Max() - Result.LastValidPacketID + CurrentPacketID));

		// Check if this is a significant gap worth requesting
		bool bIsSignificantGap = GapSize >= GSignificantGapLogThreshold;

		// Check throttling: only request if enough time has passed and we haven't already requested this packet
		double CurrentTime = FPlatformTime::Seconds();
		bool bCanSendRequest = (CurrentTime - LastRequestTime) > GSendMissingPacketIdDeltaSeconds;
		bool bNotAlreadyRequested = GReceivedPacketHistory != 0
			? LastRequestedSequence != FirstMissingSequence : LastRequestedPacketID != FirstMissingPacketID;

		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Reliability][DiscontinuityDetector] Gap analysis: TotalGaps=%d, FirstMissingID=%d, GapSize=%d, Significant=%s, CanSend=%s (cooldown=%.2fs elapsed/%.2fs required), NotAlreadyRequested=%s (lastReq=%d)"),
			Result.TotalGaps, FirstMissingPacketID, GapSize,
			bIsSignificantGap ? TEXT("YES") : TEXT("NO"),
			bCanSendRequest ? TEXT("YES") : TEXT("NO"),
			CurrentTime - LastRequestTime, GSendMissingPacketIdDeltaSeconds,
			bNotAlreadyRequested ? TEXT("YES") : TEXT("NO"),
			LastRequestedPacketID);

		if (bIsSignificantGap && bCanSendRequest && bNotAlreadyRequested)
		{
			Result.bShouldRequestMissing = true;
			Result.RequestMissingPacketID = FirstMissingPacketID;
			if (GReceivedPacketHistory != 0)
			{
				PendingRequestSequence = FirstMissingSequence;
			}

			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][DiscontinuityDetector] >>> REQUEST CANDIDATE for missing PacketID %d via discontinuity path (gap=%d, current=%d)"),
				FirstMissingPacketID, GapSize, CurrentPacketID);
		}
		else
		{
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Reliability][DiscontinuityDetector] Request suppressed for missing PacketID %d - Significant=%s, CanSend=%s, NotAlreadyRequested=%s"),
				FirstMissingPacketID,
				bIsSignificantGap ? TEXT("YES") : TEXT("NO"),
				bCanSendRequest ? TEXT("YES") : TEXT("NO"),
				bNotAlreadyRequested ? TEXT("YES") : TEXT("NO"));
		}
	}
	else
	{
		if (!Result.bFoundDiscontinuity)
		{
			UE_LOG(LogTsRepThread, VeryVerbose, TEXT("[Reliability][DiscontinuityDetector] No discontinuities found in window scan (PacketID %d)"), CurrentPacketID);
		}
	}

	return Result;
}

// Client Side.
void FPacketDiscontinuityDetector::MarkMissingRequestSent(uint16 MissingPacketID)
{
	if (MissingPacketID == 0)
	{
		return;
	}
	if (GReceivedPacketHistory != 0)
	{
		// The selected key survives prefix cleanup between detection and the socket
		// result. Do not remap an old pre-wrap candidate relative to a newer anchor.
		if (PendingRequestSequence == InvalidReceivedSequence ||
			PacketIDFromReceivedSequence(PendingRequestSequence) != MissingPacketID)
		{
			return;
		}
		LastRequestedSequence = PendingRequestSequence;
		PendingRequestSequence = InvalidReceivedSequence;
	}

	LastRequestTime = FPlatformTime::Seconds();
	LastRequestedPacketID = MissingPacketID;
	UE_LOG(LogTsRepThread, Verbose,
		TEXT("[Reliability][DiscontinuityDetector] Committed sent missing request: MissingID=%d"),
		MissingPacketID);
}

// Client Side.
void FPacketDiscontinuityDetector::RemoveCachedPacketPrefix(int32 Count)
{
	Count = FMath::Clamp(Count, 0, PacketCache.Num());
	for (int32 Index = 0; Index < Count; ++Index)
	{
		const int64 Sequence = ReceivedPacketSequences[Index];
		if (int32* Occurrences = ReceivedPacketCounts.Find(Sequence))
		{
			if (--(*Occurrences) == 0)
			{
				ReceivedPacketCounts.Remove(Sequence);
			}
		}
	}
	PacketCache.RemoveAt(0, Count, EAllowShrinking::No);
	ReceivedPacketSequences.RemoveAt(0, Count, EAllowShrinking::No);
}

// Client Side.
void FPacketDiscontinuityDetector::CleanupCache(int32 FirstDiscontinuityIndex)
{
	if (FirstDiscontinuityIndex > 0 && FirstDiscontinuityIndex < PacketCache.Num())
	{
		if (GReceivedPacketHistory != 0)
		{
			RemoveCachedPacketPrefix(FirstDiscontinuityIndex);
		}
		else
		{
			PacketCache.RemoveAt(0, FirstDiscontinuityIndex);
		}
		UE_LOG(LogTsRepThread, Log, TEXT("[Missing PacketID Detector] Cleaned packet cache: removed %d entries"), FirstDiscontinuityIndex);
	}
}

// Client Side.
void FPacketDiscontinuityDetector::ClearCache()
{
	PacketCache.Empty();
	ReceivedPacketSequences.Empty();
	ReceivedPacketCounts.Empty();
	ReceivedSequenceHighWater = InvalidReceivedSequence;
	LastRequestedSequence = InvalidReceivedSequence;
	PendingRequestSequence = InvalidReceivedSequence;
	LastRequestTime = 0.0;
	LastRequestedPacketID = 0;
	UE_LOG(LogTsRepThread, Log, TEXT("[Missing PacketID Detector] Cleared entire packet cache due to major discontinuity"));
}

// Client Side.
bool FPacketDiscontinuityDetector::IsSequenceDiscontinuous(uint16 Previous, uint16 Current) const
{
	if (Current < Previous)
	{
		// Backward packets (Current < Previous) are NEVER missing-packet gaps:
		//  - small backward gap = a LATE / out-of-order packet that already arrived elsewhere
		//  - large backward gap = a normal uint16 wrap (65534 -> 1; IDs 0/65535 are never generated)
		// The OLD logic inverted this -- `Gap < threshold` returned true for small backward gaps,
		// flagging late packets as discontinuities. Under heavy reordering that flooded the server
		// with FALSE missing-packet requests (observed ClientReportedOutOfOrderReceives 10x gap
		// events); the resends came back as duplicates/OOO and the client never advanced its
		// CachedLastPacketID -> reliable stream frozen. Returning false here stops the false
		// requests. Real gaps (including wrap-crossing) are still caught by the PRIMARY detector
		// FMissingPacketDetector::CheckForMissingPackets, so this secondary cache scanner does not
		// need to flag backward pairs.
		return false;
	}
	else
	{
		// Normal case: packets should be sequential
		const int32 ForwardDistance = static_cast<int32>(Current) - Previous;
		// A late pre-wrap packet is numerically large after the stream wraps to 1.
		// It must not create an almost-full-cycle forward gap in the arrival history.
		return ForwardDistance > 1 &&
			(GReceivedPacketHistory == 0 || ForwardDistance < GPacketSequenceOverflowThreshold);
	}
}

// Client Side.
void FPacketDiscontinuityDetector::LogDiscontinuity(uint16 Previous, uint16 Current, int32 PrevIndex, int32 CurrIndex, uint16 CurrentPacketID) const
{
	int32 GapSize = (Current > Previous) ? (Current - Previous - 1) : (TNumericLimits<uint16>::Max() - Previous + Current);

	// Only log significant gaps to reduce noise
	if (GapSize > GSignificantGapLogThreshold)
	{
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Missing PacketID Detector] Significant packet discontinuity: %d[%d] -> %d[%d] (gap: %d packets). Processing: %d"),
			Previous, PrevIndex, Current, CurrIndex, GapSize, CurrentPacketID);
	}
	else
	{
		UE_LOG(LogTsRepThread, Verbose,
			TEXT("[Missing PacketID Detector] Minor packet discontinuity: %d[%d] -> %d[%d] (gap: %d packets). Processing: %d"),
			Previous, PrevIndex, Current, CurrIndex, GapSize, CurrentPacketID);
	}
}

// Client Side.
FPacketProcessResult FPacketIDManager::ProcessPacket(uint16 PacketID, uint16 CurrentCachedLastID,
	double NowSeconds)
{
	FPacketProcessResult Result;
	Result.NewCachedID = CurrentCachedLastID;
	if (!TsRepPacketSeq::IsValid(PacketID) || (CurrentCachedLastID != 0 && !TsRepPacketSeq::IsValid(CurrentCachedLastID)))
	{
		Result.bShouldUpdateCachedID = false;
		return Result;
	}

	UE_LOG(LogTsRepThread, VeryVerbose, TEXT("[Missing PacketID Detector] Processing packet %d (last cached: %d)"), PacketID, CurrentCachedLastID);

	// 1. Check for missing packets and determine cache update strategy
	auto MissingResult = MissingDetector.CheckForMissingPackets(PacketID, CurrentCachedLastID, NowSeconds);
	Result.bShouldSendMissingReport = MissingResult.bShouldSendReport;
	Result.bPacketWasMissing = MissingResult.bPacketWasMissing;
	Result.MissingPacketID = MissingResult.MissingPacketID;
	// Propagate per-call reliability metric deltas up to the caller.
	Result.GapEvents = MissingResult.GapEvents;
	Result.LargeGapEvents = MissingResult.LargeGapEvents;
	Result.OutOfOrderReceives = MissingResult.OutOfOrderReceives;
	Result.DeadlockPreventionEvents = MissingResult.DeadlockPreventionEvents;
	Result.ExpectedSlots = MissingResult.ExpectedSlots;
	Result.MissingSlots = MissingResult.MissingSlots;
	Result.RecoveredSlots = MissingResult.RecoveredSlots;

	ObserveSkippedPacket(PacketID, false);
	if (MissingResult.bShouldUpdateCache && (MissingResult.LargeGapEvents || MissingResult.DeadlockPreventionEvents))
	{
		RecordSkippedRange(TsRepPacketSeq::Next(CurrentCachedLastID),
			PacketID == 1 ? uint16(TsRepPacketSeq::Period) : uint16(PacketID - 1), false, NowSeconds);
		Result.bShouldSendMissingReport = false; // Bounded obligation path owns this request.
	}

	// 2. Respect the missing detector's cache update decision
	Result.bShouldUpdateCachedID = MissingResult.bShouldUpdateCache;
	if (!Result.bShouldUpdateCachedID)
	{
		// Keep the current cached ID, don't advance it
		Result.NewCachedID = CurrentCachedLastID;
		UE_LOG(LogTsRepThread, Log, TEXT("[Missing PacketID Detector] Cache update blocked - keeping cached ID at %d"), CurrentCachedLastID);
	}
	else
	{
		// Safe to update cache to current packet
		Result.NewCachedID = PacketID;
		UE_LOG(LogTsRepThread, VeryVerbose, TEXT("[Missing PacketID Detector] Updating cached ID to %d"), PacketID);
	}

	// 3. Received-history mode records every arrival, including a minor late fill.
	// Preserve the original minor-reorder exclusion in legacy mode for same-binary A/B.
	bool bIsMinorOutOfOrder = false;
	if (GReceivedPacketHistory == 0 && !Result.bShouldUpdateCachedID && TsRepPacketSeq::Diff(PacketID, CurrentCachedLastID) > 0)
	{
		const uint32 BackwardGap = TsRepPacketSeq::Forward(PacketID, CurrentCachedLastID);
		if (BackwardGap <= (uint16)GOutOfOrderToleranceWindow)
		{
			bIsMinorOutOfOrder = true;
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Missing PacketID Detector] Minor out-of-order PacketID %d (cached=%d, backward gap=%d <= tolerance=%d) - skipping discontinuity cache to prevent false gap detection"),
				PacketID, CurrentCachedLastID, BackwardGap, GOutOfOrderToleranceWindow);
		}
	}
	if (!bIsMinorOutOfOrder)
	{
		DiscontinuityDetector.AddPacket(PacketID);
	}

	// 4. Detect discontinuities for logging purposes
	auto DiscontinuityResult = DiscontinuityDetector.DetectDiscontinuities(PacketID);
	if (DiscontinuityResult.bFoundDiscontinuity)
	{
		UE_LOG(LogTsRepThread, Verbose, TEXT("[Missing PacketID Detector] Discontinuities detected in cache: %d gaps"),
			DiscontinuityResult.TotalGaps);

		// Propagate discontinuity missing packet request
		if (DiscontinuityResult.bShouldRequestMissing)
		{
			Result.bDiscontinuityRequestMissing = true;
			Result.DiscontinuityMissingPacketID = DiscontinuityResult.RequestMissingPacketID;

			UE_LOG(LogTsRepThread, Warning, TEXT("[Missing PacketID Detector] Discontinuity detector flagged missing packet %d for request"),
				DiscontinuityResult.RequestMissingPacketID);
		}
	}

	// 5. Clean up discontinuity cache if we sent a missing report OR if cache is getting too large
	if (Result.bShouldSendMissingReport && DiscontinuityResult.bFoundDiscontinuity)
	{
		DiscontinuityDetector.CleanupCache(DiscontinuityResult.FirstDiscontinuityIndex);
		UE_LOG(LogTsRepThread, Log, TEXT("[Missing PacketID Detector] Cleaned discontinuity cache after missing report sent"));
	}
	else if (!Result.bShouldUpdateCachedID && DiscontinuityDetector.GetCacheSize() > GetSafeBunchPacketIDListNumLimitation() / 2)
	{
		// If we're in "waiting for missing packets" state and cache is getting large, clear it
		DiscontinuityDetector.ClearCache();
		UE_LOG(LogTsRepThread, Log, TEXT("[Missing PacketID Detector] Cleared discontinuity cache during missing packet wait to prevent bloat"));
	}

	return Result;
}


// Console writes publish atomic snapshots; mutable protocol state stays on Main.
// Only the console manager writes the backing value; replication reads the atomic mirror.
static int32 GClientObjResyncRequestEnabled = 1;
static TAtomic<int32> GClientObjResyncRequestEnabledAtomic{1};
static FAutoConsoleVariableRef CVarClientObjResyncRequestEnabled(
	TEXT("tsrep.ClientObjResyncRequestEnabled"), GClientObjResyncRequestEnabled, TEXT("Request owner object resync after an unrecoverable skipped gap."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Variable)
	{
		GClientObjResyncRequestEnabledAtomic.Store(Variable->GetInt());
	}));
// Only the console manager writes the backing value; replication reads the atomic mirror.
static float GClientObjResyncRequestIntervalSeconds = 6.0f;
static TAtomic<float> GClientObjResyncRequestIntervalSecondsAtomic{6.0f};
static FAutoConsoleVariableRef CVarClientObjResyncRequestIntervalSeconds(
	TEXT("tsrep.ClientObjResyncRequestIntervalSeconds"), GClientObjResyncRequestIntervalSeconds, TEXT("Seconds between retries; client must exceed server limit. Effective minimum is locally known server interval + 0.5s (remote overrides require matching local configuration). Default 6s."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Variable)
	{
		GClientObjResyncRequestIntervalSecondsAtomic.Store(Variable->GetFloat());
	}));
// Only the console manager writes the backing value; replication reads the atomic mirror.
static int32 GClientObjResyncRequestMaxAttempts = 3;
static TAtomic<int32> GClientObjResyncRequestMaxAttemptsAtomic{3};
static FAutoConsoleVariableRef CVarClientObjResyncRequestMaxAttempts(
	TEXT("tsrep.ClientObjResyncRequestMaxAttempts"), GClientObjResyncRequestMaxAttempts, TEXT("Maximum attempts per object resync incident, including failed sends (1..32)."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Variable)
	{
		GClientObjResyncRequestMaxAttemptsAtomic.Store(Variable->GetInt());
	}));

static int32 GClientObjResyncMaxPerSession = 10;
static TAtomic<int32> GClientObjResyncMaxPerSessionAtomic{10};
static FAutoConsoleVariableRef CVarClientObjResyncMaxPerSession(
	TEXT("tsrep.ClientObjResyncMaxPerSession"), GClientObjResyncMaxPerSession, TEXT("Maximum new request IDs per wire session (minimum 0); retries share the ID. Exhaustion stops sending until a new wire session."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Variable)
	{
		GClientObjResyncMaxPerSessionAtomic.Store(Variable->GetInt());
	}));

static float GClientObjResyncBackoffMaxSeconds = 60.0f;
static TAtomic<float> GClientObjResyncBackoffMaxSecondsAtomic{60.0f};
static FAutoConsoleVariableRef CVarClientObjResyncBackoffMaxSeconds(
	TEXT("tsrep.ClientObjResyncBackoffMaxSeconds"), GClientObjResyncBackoffMaxSeconds, TEXT("Completed resync cooldown doubles from client interval, capped here (at least effective interval). Only a new wire resets backoff; travel and same-wire proof do not."),
	FConsoleVariableDelegate::CreateLambda([](IConsoleVariable* Variable)
	{
		GClientObjResyncBackoffMaxSecondsAtomic.Store(Variable->GetFloat());
	}));

static const bool GClientObjResyncCVarsInitialized = []()
{
	GClientObjResyncMaxPerSessionAtomic.Store(GClientObjResyncMaxPerSession);
	GClientObjResyncBackoffMaxSecondsAtomic.Store(GClientObjResyncBackoffMaxSeconds);
	GClientObjResyncRequestEnabledAtomic.Store(GClientObjResyncRequestEnabled);
	GClientObjResyncRequestIntervalSecondsAtomic.Store(GClientObjResyncRequestIntervalSeconds);
	GClientObjResyncRequestMaxAttemptsAtomic.Store(GClientObjResyncRequestMaxAttempts);
	return true;
}();

void FPacketIDManager::ObserveObjResyncWorldEpoch(uint32 Epoch)
{
	if (bHasObjResyncWorldEpoch && ObjResyncWorldEpoch != Epoch)
	{
		// World teardown supersedes repair work, but is not permission to restart packet/RPC IDs.
		SkippedRanges.Empty();
		RefreshSkippedHeads();
		bObjResyncNeeded = false;
		bObjResyncSuperseded = true;
		ObjResyncRequestId = 0;
		ObjResyncAttempts = 0;
		ObjResyncExpectedTiers = ObjResyncAckedTiers = 0;
		++SkippedRevision;
	}
	ObjResyncWorldEpoch = Epoch;
	bHasObjResyncWorldEpoch = true;
}

DECLARE_DWORD_ACCUMULATOR_STAT(TEXT("NumClientObjResyncBudgetExhausted"), STAT_NumClientObjResyncBudgetExhausted, STATGROUP_TsRepThread);

uint32 FPacketIDManager::PrepareObjResyncRequest(uint64 WireSession, double NowSeconds, PLAYER_UNIQUE_TYPE PlayerId)
{
	if (!WireSession) return 0;
	if (ObjResyncBudgetWireSession != WireSession)
	{
		ObjResyncBudgetWireSession = WireSession;
		ObjResyncSessionRequests = ObjResyncCompleted = 0;
		LastObjResyncCompletedTime = -1.0;
		bObjResyncBudgetExhausted = false;
	}
	if (ObjResyncWireSession && ObjResyncWireSession != WireSession)
	{
		Reset(); // Revoked wire obligations cannot be sent on its successor.
		return 0;
	}
	ObjResyncWireSession = WireSession;
	if (bObjResyncSuperseded || !bObjResyncNeeded || !GClientObjResyncRequestEnabledAtomic.Load()) return 0;
	const double Interval = TsRepObjResyncPolicy::ClientIntervalSeconds(
		GClientObjResyncRequestIntervalSecondsAtomic.Load(), TsRepObjResyncPolicy::ServerIntervalSeconds());
	if (bObjResyncBudgetExhausted) return 0;
	if (!ObjResyncRequestId)
	{
		const int32 Budget = FMath::Max(0, GClientObjResyncMaxPerSessionAtomic.Load());
		if (ObjResyncSessionRequests >= Budget)
		{
			bObjResyncBudgetExhausted = true;
			++NumClientObjResyncBudgetExhausted;
			INC_DWORD_STAT(STAT_NumClientObjResyncBudgetExhausted);
			UE_LOG(LogTsRepThread, Warning, TEXT("[Reliability] Client object resync budget exhausted: player=%llu wire=%llu requests=%d budget=%d completed=%d; stopping resync until new wire session."),
				PlayerId, WireSession, ObjResyncSessionRequests, Budget, ObjResyncCompleted);
			return 0;
		}
		const double Backoff = TsRepObjResyncPolicy::BackoffSeconds(Interval,
			GClientObjResyncBackoffMaxSecondsAtomic.Load(), ObjResyncCompleted);
		if (LastObjResyncCompletedTime >= 0.0 && !(NowSeconds - LastObjResyncCompletedTime >= Backoff)) return 0;
	}
	if ((LastObjResyncRequestWireSession == WireSession && LastObjResyncRequestTime >= 0.0 && !(NowSeconds - LastObjResyncRequestTime >= Interval)) ||
		ObjResyncAttempts >= FMath::Clamp(GClientObjResyncRequestMaxAttemptsAtomic.Load(), 1, 32)) return 0;
	if (!ObjResyncRequestId)
	{
		if (NextObjResyncRequestId == MAX_uint32) return 0; // Never alias a delayed ACK on this wire.
		ObjResyncRequestId = ++NextObjResyncRequestId;
		++ObjResyncSessionRequests;
		ObjResyncRevision = SkippedRevision;
	}
	++ObjResyncAttempts;
	LastObjResyncRequestWireSession = WireSession;
	LastObjResyncRequestTime = NowSeconds; // Reserve before send; failures cannot busy-loop.
	return ObjResyncRequestId;
}

bool FPacketIDManager::ObserveObjResyncAck(uint64 WireSession, uint32 RequestId, uint8 ExpectedTiers, uint8 AckedTiers, double NowSeconds)
{
	if (bObjResyncSuperseded || !WireSession || WireSession != ObjResyncWireSession || !RequestId || RequestId != ObjResyncRequestId ||
		!ExpectedTiers || (ExpectedTiers & ~uint8(15)) || !AckedTiers || (AckedTiers & ~ExpectedTiers) ||
		(ObjResyncExpectedTiers && ObjResyncExpectedTiers != ExpectedTiers)) return false;
	ObjResyncExpectedTiers = ExpectedTiers;
	ObjResyncAckedTiers |= AckedTiers;
	if (ObjResyncAckedTiers != ExpectedTiers) return false;
	++ObjResyncCompleted;
	LastObjResyncCompletedTime = NowSeconds < 0.0 ? FPlatformTime::Seconds() : NowSeconds;
	// Completion is the server's resend handoff, not game-thread property application.
	// Never erase gaps discovered while that handoff was in flight.
	bObjResyncNeeded = SkippedRevision != ObjResyncRevision;
	if (!bObjResyncNeeded)
	{
		SkippedRanges.Empty();
		RefreshSkippedHeads();
	}
	ObjResyncRequestId = 0;
	ObjResyncAttempts = 0;
	ObjResyncExpectedTiers = ObjResyncAckedTiers = 0;
	return true;
}

void FTsRepRunnable::ClientTickObjResync(double NowSeconds)
{
	IS_TS_REP_THREAD();
	FScopeLock Lock(&ClientEndpointHandshakeMutex);
	PacketIDManager.ObserveObjResyncWorldEpoch(FTsRep::Cache().ClientWorldEpoch.Load());
	const uint64 WireSession = ActiveWireSessionId.Load();
	if (bPlayingReplay || bReconnectWatchdogPausedForMapLoad || !WireSession) return;
	const uint32 RequestId = PacketIDManager.PrepareObjResyncRequest(WireSession, NowSeconds, ClientPlayerId.Load());
	if (!RequestId || !CanSendClientMessage(WireSession, false)) return;
	FTsRepWriter Writer;
	const TsRepClientWire::FHeader Header{FTsRep::Cache().ServerDSPort, ServerPort.Load(),
		ClientPlayerId.Load(), WireSession, GIsWaterMarkEnabled ? FTsRep::Cache().ServerWatermark.Load() : uint8(0)};
	if (!TsRepClientWire::WriteObjResyncRequest(Writer, Header, RequestId)) return;
	FinalizeC2SDatagram(Writer);
#if WITH_DEV_AUTOMATION_TESTS
	if (ObjResyncSendForTests) { ObjResyncSendForTests(Writer); return; }
#endif
	int32 BytesSent = 0;
	FTsRep::Instance().SendTo(ClientSocket, Writer.GetBuffer(), Writer.GetDataSize(), BytesSent, *RemoteServerAddress);
	ClientProfileInfo.ClientSentBytes += BytesSent;
	ClientProfileInfo.ClientSentTimeSecond = NowSeconds;
	UE_LOG(LogTsRepThread, Log, TEXT("[Reliability] Object resync request %u, wire=%llu attempt=%d bytes=%d"),
		RequestId, WireSession, PacketIDManager.ObjResyncAttempts, BytesSent);
}

bool FTsRepRunnable::ClientReceiveObjResyncAck(const void* Data, SIZE_T Size)
{
	IS_TS_REP_THREAD();
	// Fixed shape, mandatory CRC for this new control only. Never misparse an old control.
	if (!Data || Size != 17) return false;
	FTsRepReader Reader(Data, Size, false);
	uint8 Marker = 0, Expected = 0, Acked = 0;
	uint64 WireSession = 0;
	uint32 RequestId = 0;
	uint16 CRC = 0;
	Reader << Marker; Reader << WireSession; Reader << RequestId; Reader << Expected; Reader << Acked; Reader << CRC;
	if (Reader.HasReadError() || Marker != ServerMarker_ObjResyncAck ||
		CRC != FTsRepUtils::ComputeDatagramCRC16(static_cast<const uint8*>(Data), Size - sizeof(CRC))) return false;
	FScopeLock Lock(&ClientEndpointHandshakeMutex);
	PacketIDManager.ObserveObjResyncWorldEpoch(FTsRep::Cache().ClientWorldEpoch.Load());
	if (WireSession != ActiveWireSessionId.Load()) return false;
	return PacketIDManager.ObserveObjResyncAck(WireSession, RequestId, Expected, Acked);
}

void FPacketIDManager::RefreshSkippedHeads()
{
	FirstSkippedRawID = FirstSkippedDividedID = 0;
	for (const FSkippedRange& Range : SkippedRanges)
	{
		uint16& Head = Range.bDivided ? FirstSkippedDividedID : FirstSkippedRawID;
		if (Head == 0) Head = TsRepClientFlowControl::MissingPacketAt(Range.First, Range.NextOffset);
	}
}

void FPacketIDManager::DropSkippedRange(int32 Index, const TCHAR* Reason)
{
	const FSkippedRange& Range = SkippedRanges[Index];
	++NumReliableGapDropped;
	INC_DWORD_STAT(STAT_NumReliableGapDropped);
	UE_LOG(LogTsRepThread, Warning,
		TEXT("[Reliability] Dropping %s skipped gap [%u..%u]: %s, attempts=%d. NumReliableGapDropped=%llu"),
		Range.bDivided ? TEXT("divided") : TEXT("raw"), Range.First, Range.Last, Reason, Range.Attempts, NumReliableGapDropped);
	bObjResyncNeeded = true;
	++SkippedRevision; // A prior ACK cannot erase a newer unrecoverable gap.
	SkippedRanges.RemoveAt(Index);
	RefreshSkippedHeads();
}

void FPacketIDManager::RecordSkippedRange(uint16 First, uint16 Last, bool bDivided, double NowSeconds)
{
	if (!TsRepPacketSeq::IsValid(First) || !TsRepPacketSeq::IsValid(Last)) return;
	if (SkippedRanges.Num() == 16) DropSkippedRange(0, TEXT("range capacity"));
	++SkippedRevision;
	FSkippedRange Range{First, Last, bDivided, NowSeconds < 0.0 ? FPlatformTime::Seconds() : NowSeconds};
	Range.Pending.Init(true, TsRepPacketSeq::Forward(First, Last) + 1);
	SkippedRanges.Add(MoveTemp(Range));
	RefreshSkippedHeads();
	++NumReliableGapAbandoned;
	INC_DWORD_STAT(STAT_NumReliableGapAbandoned);
	UE_LOG(LogTsRepThread, Warning,
		TEXT("[Reliability] Abandoned %s cache gap [%u..%u]; recovery limited to 5 attempts / 30 seconds. NumReliableGapAbandoned=%llu"),
		bDivided ? TEXT("divided") : TEXT("raw"), First, Last, NumReliableGapAbandoned);
}

void FPacketIDManager::ObserveSkippedPacket(uint16 Id, bool bDivided)
{
	if (!TsRepPacketSeq::IsValid(Id)) return;
	for (int32 Index = SkippedRanges.Num() - 1; Index >= 0; --Index)
	{
		FSkippedRange& Range = SkippedRanges[Index];
		if (Range.bDivided != bDivided) continue;
		const int32 Offset = TsRepPacketSeq::Forward(Range.First, Id);
		if (Offset >= Range.Pending.Num()) continue;
		Range.Pending[Offset] = false;
		// Each recorded bit is visited at most once as this range's cursor advances.
		// Singleton/sparse clears never scan the 65534-ID serial domain.
		while (Range.NextOffset < Range.Pending.Num() && !Range.Pending[Range.NextOffset]) ++Range.NextOffset;
		if (Range.NextOffset == Range.Pending.Num()) SkippedRanges.RemoveAt(Index);
	}
	RefreshSkippedHeads();
}

uint16 FPacketIDManager::PrepareSkippedRequest(bool bDivided, uint16 CachedID, double NowSeconds)
{
	for (int32 Index = 0; Index < SkippedRanges.Num();)
	{
		FSkippedRange& Range = SkippedRanges[Index];
		if (Range.bDivided != bDivided) { ++Index; continue; }
		const uint16 Id = TsRepClientFlowControl::MissingPacketAt(Range.First, Range.NextOffset);
		const bool bUnsafeDistance = TsRepPacketSeq::IsValid(CachedID) &&
			(TsRepPacketSeq::Forward(Id, CachedID) >= TsRepPacketSeq::Period / 2 ||
			 TsRepPacketSeq::Forward(Id, CachedID) + 1 >= uint32(FMath::Max(1, GLargePacketGapThreshold)));
		if (Range.Attempts >= 5 || NowSeconds - Range.CreatedSeconds >= 30.0 || bUnsafeDistance)
		{
			DropSkippedRange(Index, bUnsafeDistance ? TEXT("unsafe serial distance") : TEXT("retry budget exhausted"));
			continue;
		}
		++Index;
	}
	if (!TsRepPacketSeq::IsValid(CachedID)) return 0;
	double& LastRequest = bDivided ? LastDividedRequestTime : LastSkippedRawRequestTime;
	if (NowSeconds - LastRequest <= GSendMissingPacketIdDeltaSeconds) return 0;
	for (FSkippedRange& Range : SkippedRanges)
	{
		if (Range.bDivided != bDivided) continue;
		++Range.Attempts;
		LastRequest = NowSeconds;
		return TsRepClientFlowControl::MissingPacketAt(Range.First, Range.NextOffset);
	}
	return 0;
}

void FPacketIDManager::Reset()
{
	MissingDetector.Reset();
	DiscontinuityDetector.ClearCache();

	// Per-session state previously held as `static thread_local` inside
	// ProcessMissingBunchPacketIdCheck. Reset here so reconnects re-arm the
	// startup-delay window and the divided-packet missing tracker.
	BunchDataSizeSum = 0;
	NumReliableGapAbandoned = 0;
	SkippedRanges.Empty();
	NumReliableGapDropped = 0;
	bObjResyncNeeded = bObjResyncSuperseded = false;
	ObjResyncWorldEpoch = 0;
	bHasObjResyncWorldEpoch = false;
	ObjResyncWireSession = 0;
	SkippedRevision = ObjResyncRevision = 0;
	ObjResyncRequestId = 0; // Keep correlation monotonic even for an exact-wire proof refresh.
	ObjResyncAttempts = 0;
	// Preserve session budget, completion backoff and last-send wire/time across same-wire proof/travel.
	ObjResyncExpectedTiers = ObjResyncAckedTiers = 0;
	FirstSkippedRawID = FirstSkippedDividedID = 0;
	LastSkippedRawRequestTime = LastDividedRequestTime = -1.0;
	LastPeriodicCheckTime = 0.0;
	FirstCallTime = -1.0;
	LastReportedDividedMissingID = 0;
	ReceivedDividedPacketIDsAhead.Empty();

	// Logged at Log level so ops can confirm the optimization (thread_local→member migration)
	// is working: every reconnect / UndoHandshake should produce one of these lines, and the
	// proactive startup-delay window should observably re-arm afterwards.
	UE_LOG(LogTsRepThread, Log,
		TEXT("[Reliability][Client] FPacketIDManager session state cleared "
		     "(startup-delay re-armed, divided-missing tracker cleared)."));
}

// Client Side.
FMissingPacketResult FMissingPacketDetector::CheckForMissingPackets(uint16 CurrentPacketID,
	uint16 LastKnownPacketID, double NowSeconds)
{
	const double CurrentTime = ResolveReliabilityNowSeconds(NowSeconds);
	FMissingPacketResult Result;
	Result.bShouldUpdateCache = false;
	if (!TsRepPacketSeq::IsValid(CurrentPacketID) || (LastKnownPacketID != 0 && !TsRepPacketSeq::IsValid(LastKnownPacketID))) return Result;

	UpdateRealTimeLossGauge(CurrentPacketID);
	if (LastKnownPacketID == 0)
	{
		Result.bShouldUpdateCache = true;
		RateHighWaterMark = CurrentPacketID;
		Result.ExpectedSlots = 1;
		return Result;
	}

	// ---- Packet-missing-rate accounting (independent of cache-update gating) ----
	// Drive the rate purely off a monotonic high-water-mark so each packet slot is
	// counted exactly once, regardless of whether the cache advance below is deferred
	// while we wait for a resend. Only forward advances within a sane window count:
	//   ExpectedSlots += advance        (how many slots this jump spanned)
	//   MissingSlots  += advance - 1    (the skipped ones)
	// Backward / out-of-order packets contribute nothing to the forward booking
	// below; forward wraps use the same serial arithmetic as ordinary advances — but a backward one may CREDIT BACK a slot booked earlier (see next block).
	//
	// Credit-back: has a slot we previously booked as missing now arrived?
	// This runs BEFORE the forward-advance booking below, so a single packet can never be
	// both freshly-booked and credited in the same call. The dominant hit here is a late /
	// out-of-order packet whose ID sits below the high-water-mark — exactly the case that a
	// forward-only counter would score as permanent loss. Credit-back only removes what was
	// actually booked (see the tracking-set population below), so it can never over-credit.
	if (GMissingRatePendingSlotCap > 0 && PendingMissingSlots.Remove(CurrentPacketID) > 0)
	{
		Result.RecoveredSlots = 1;
	}

	if (RateHighWaterMark == 0)
	{
		// First packet of the session: establish the baseline, count it as 1 received slot.
		RateHighWaterMark = CurrentPacketID;
		Result.ExpectedSlots = 1;
		Result.MissingSlots = 0;
	}
	else if (TsRepPacketSeq::IsNewer(RateHighWaterMark, CurrentPacketID))
	{
		uint32 Advance = TsRepPacketSeq::Forward(RateHighWaterMark, CurrentPacketID);
		// Guard against a uint16 wraparound being misread as a huge forward jump: an advance
		// beyond the overflow threshold is almost certainly a reset/wrap, not real loss.
		if (Advance < static_cast<uint32>(GPacketSequenceOverflowThreshold))
		{
			// Clamp a single outlier advance so it can't dominate the long-run rate.
			const bool bClamped = (GMissingRateMaxCountableGap > 0 && Advance > static_cast<uint32>(GMissingRateMaxCountableGap));
			if (bClamped)
			{
				Advance = static_cast<uint32>(GMissingRateMaxCountableGap);
			}
			Result.ExpectedSlots = Advance;
			Result.MissingSlots = Advance - 1;

			// Track the freshly-skipped slots so a later out-of-order / resent arrival can
			// credit them back. We track exactly Result.MissingSlots IDs starting right after
			// the old high-water-mark: [RateHighWaterMark+1 .. RateHighWaterMark+MissingSlots].
			// When the advance was NOT clamped this is the full skipped range; when it WAS
			// clamped it is the *first* MissingSlots slots of the jump — which is exactly where
			// resend bursts land (the server retransmits the earliest missing IDs first, so the
			// late arrivals carry low IDs adjacent to the old HWM, e.g. "received 165 while cached
			// at 411"). Tracking the clamped jump's leading slots is therefore what lets the
			// long-reorder tail be credited instead of scored as permanent loss.
			//
			// Invariant: we add exactly Result.MissingSlots IDs here, so the number tracked always
			// equals the number booked as missing — credit-back can never exceed what was booked,
			// clamped or not. (Clamping still bounds the rate contribution AND the tracked count,
			// so one outlier advance cannot dominate the metric or bloat the set.)
			if (GMissingRatePendingSlotCap > 0 && Result.MissingSlots > 0)
			{
				for (uint32 SlotOffset = 1; SlotOffset <= Result.MissingSlots; ++SlotOffset)
				{
					// At cap: drop one existing tracked slot (it stays counted as missing —
					// the conservative direction). TSet has no FIFO ordering, so the victim is
					// arbitrary; this only degrades credit-back recall past the cap, never
					// correctness of anything else.
					if (PendingMissingSlots.Num() >= GMissingRatePendingSlotCap)
					{
						for (auto It = PendingMissingSlots.CreateIterator(); It; ++It) { It.RemoveCurrent(); break; }
					}
					PendingMissingSlots.Add(TsRepClientFlowControl::MissingPacketAt(RateHighWaterMark, SlotOffset));
				}
			}
		}
		RateHighWaterMark = CurrentPacketID;
	}

	// Detect if packets are missing
	const uint16 ExpectedNextPacketID = TsRepPacketSeq::Next(LastKnownPacketID);
	const int32 Distance = TsRepPacketSeq::Diff(ExpectedNextPacketID, CurrentPacketID);
	// A cache advance/reset can replace the unresolved gap. Never let the previous gap's recovery
	// age force an immediate give-up for this new missing ID.
	if (RecoveryMissingID != 0 && RecoveryMissingID != ExpectedNextPacketID)
	{
		FirstMissingReportTime = -1.0;
		RecoveryMissingID = 0;
		LastReportedMissingID = 0;
	}

	if (Distance > 0)
	{
		// Gap detected - packets are missing
		Result.GapEvents = 1;

		UE_LOG(LogTsRepThread, Warning, TEXT("[Missing PacketID Detector] Gap detected: Expected %d, received %d (missing %d packets)"),
			ExpectedNextPacketID, CurrentPacketID, Distance);

		// Check if enough time has passed since last report
		bool bCanSendReport = (CurrentTime - LastSendTime) > GSendMissingPacketIdDeltaSeconds;

		// Calculate gap size to determine behavior
		uint16 GapSize = Distance;
		bool bIsLargeGap = GapSize >= FMath::Max(1, GLargePacketGapThreshold); // Large gaps might indicate connection issues

		// A newly observed missing ID must always become a send candidate. Reusing LastSendTime from
		// the previous gap can otherwise suppress this only observation; if traffic then goes quiet,
		// the receive-driven detector never gets another chance to report it. Retry cadence for an
		// already-reported gap remains enforced by the periodic path.
		bool bShouldSendImmediately = (LastReportedMissingID != ExpectedNextPacketID);
		bool bCanSendNormally = bCanSendReport && (LastReportedMissingID != ExpectedNextPacketID);

		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Reliability][MissingDetector] GAP: Expected=%d Got=%d GapSize=%d (threshold=%d, IsLarge=%s) | Throttle: CanSend=%s (elapsed=%.2fs/%.2fs) | LastReported=%d | SendImmediate=%s CanSendNormally=%s"),
			ExpectedNextPacketID, CurrentPacketID, GapSize, GLargePacketGapThreshold,
			bIsLargeGap ? TEXT("YES") : TEXT("NO"),
			bCanSendReport ? TEXT("YES") : TEXT("NO"),
			CurrentTime - LastSendTime, GSendMissingPacketIdDeltaSeconds,
			LastReportedMissingID,
			bShouldSendImmediately ? TEXT("YES") : TEXT("NO"),
			bCanSendNormally ? TEXT("YES") : TEXT("NO"));

		if (bShouldSendImmediately || bCanSendNormally)
		{
			Result.bShouldSendReport = true;
			Result.bPacketWasMissing = true;
			Result.MissingPacketID = ExpectedNextPacketID;

			// For small gaps, be conservative and don't update cache
			// For large gaps, allow cache update to prevent getting completely stuck
			Result.bShouldUpdateCache = bIsLargeGap;
			if (bIsLargeGap)
			{
				Result.LargeGapEvents = 1;
			}

			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][MissingDetector] >>> MISSING REPORT CANDIDATE: MissingID=%d GapSize=%d Path=%s AllowCacheUpdate=%s (LargeGap threshold=%d)"),
				ExpectedNextPacketID, GapSize,
				bShouldSendImmediately ? TEXT("IMMEDIATE(new-gap)") : TEXT("NORMAL(throttle-ok)"),
				Result.bShouldUpdateCache ? TEXT("YES") : TEXT("NO(waiting for resend)"),
				GLargePacketGapThreshold);
		}
		else
		{
			// Gap exists but not sending a duplicate report right now. Deadlock age starts only
			// after the first successful NAK and never resets on periodic retries.
			const double SinceLastReportSeconds = CurrentTime - LastSendTime;
			const double RecoveryAgeSeconds = GetRecoveryAgeSeconds(CurrentTime);
			// Decoupled from the re-report cadence: the give-up budget is its own CVar so that
			// tuning tsrep.SendMissingPacketIdDeltaSeconds does not also tighten this window.
			// <=0 falls back to the legacy proportional formula (cadence * kDeadlockTimeoutMultiplier).
			double DeadlockTimeout = (GMissingPacketDeadlockTimeoutSeconds > 0.0f)
				? static_cast<double>(GMissingPacketDeadlockTimeoutSeconds)
				: (GSendMissingPacketIdDeltaSeconds * kDeadlockTimeoutMultiplier);
			const bool bHasBeenWaitingTooLong = RecoveryAgeSeconds >= 0.0
				&& RecoveryAgeSeconds > DeadlockTimeout;

			// CRITICAL: Only allow cache update if we've been waiting too long
			// Large gaps alone should NOT allow cache update - we need to wait for server response!
			Result.bShouldUpdateCache = bHasBeenWaitingTooLong;

			if (!bCanSendReport)
			{
				UE_LOG(LogTsRepThread, Log,
					TEXT("[Reliability][MissingDetector] THROTTLED: Gap detected (MissingID=%d, GapSize=%d) but cooldown not elapsed (sinceLastReport=%.2fs, need=%.2fs, remaining=%.2fs) | RecoveryAge=%.2fs DeadlockTimeout=%.2fs WaitingTooLong=%s | CacheUpdate=%s"),
					ExpectedNextPacketID, GapSize,
					SinceLastReportSeconds, GSendMissingPacketIdDeltaSeconds,
					GSendMissingPacketIdDeltaSeconds - SinceLastReportSeconds,
					RecoveryAgeSeconds,
					DeadlockTimeout,
					bHasBeenWaitingTooLong ? TEXT("YES") : TEXT("NO"),
					Result.bShouldUpdateCache ? TEXT("YES") : TEXT("NO"));
			}
			else if (LastReportedMissingID == ExpectedNextPacketID)
			{
				UE_LOG(LogTsRepThread, Log,
					TEXT("[Reliability][MissingDetector] ALREADY REPORTED: MissingID=%d still not received from server (GapSize=%d, SinceLastReport=%.2fs, RecoveryAge=%.2fs, DeadlockTimeout=%.2fs, WaitingTooLong=%s) | CacheUpdate=%s"),
					ExpectedNextPacketID, GapSize,
					SinceLastReportSeconds, RecoveryAgeSeconds, DeadlockTimeout,
					bHasBeenWaitingTooLong ? TEXT("YES") : TEXT("NO"),
					Result.bShouldUpdateCache ? TEXT("YES") : TEXT("NO"));
			}

			// If we're allowing cache update due to waiting too long, reset the missing ID to prevent infinite waiting
			if (bHasBeenWaitingTooLong)
			{
				UE_LOG(LogTsRepThread, Error,
					TEXT("[Reliability][MissingDetector] *** DEADLOCK PREVENTION TRIGGERED *** MissingID=%d GapSize=%d RecoveryAge=%.2fs (timeout=%.2fs) - forcing cache update and resetting tracking"),
					ExpectedNextPacketID, GapSize, RecoveryAgeSeconds, DeadlockTimeout);
				LastReportedMissingID = 0; // Reset to allow new requests
				FirstMissingReportTime = -1.0;
				RecoveryMissingID = 0;
				Result.DeadlockPreventionEvents = 1;
			}
		}
	}
	else if (Distance == 0)
	{
		// Sequential packet received - safe to update cache
		Result.bShouldUpdateCache = true;

		// Reset reported missing ID since we're back in sequence
		if (LastReportedMissingID > 0)
		{
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Reliability][MissingDetector] SEQUENCE RESTORED: PacketID %d received in order - resetting missing report tracking (was waiting for %d)"),
				CurrentPacketID, LastReportedMissingID);
			LastReportedMissingID = 0;
		}
		else
		{
			UE_LOG(LogTsRepThread, VeryVerbose,
				TEXT("[Reliability][MissingDetector] Sequential PacketID %d OK (last=%d)"),
				CurrentPacketID, LastKnownPacketID);
		}
		FirstMissingReportTime = -1.0;
		RecoveryMissingID = 0;
	}
	else
	{
		// Late/duplicate packets, including ID 1 after a wrap, never regress the watermark.
		Result.OutOfOrderReceives = 1;
	}

	return Result;
}

// Client Side.
void FMissingPacketDetector::MarkMissingReportSent(uint16 MissingPacketID, double NowSeconds)
{
	if (MissingPacketID == 0)
	{
		return;
	}

	const double CurrentTime = ResolveReliabilityNowSeconds(NowSeconds);
	if (RecoveryMissingID != MissingPacketID || FirstMissingReportTime < 0.0)
	{
		RecoveryMissingID = MissingPacketID;
		FirstMissingReportTime = CurrentTime;
	}

	// Retries refresh only the resend-cadence clock. The recovery-age clock above deliberately
	// remains anchored to the first successful report for this missing ID.
	LastSendTime = CurrentTime;
	LastReportedMissingID = MissingPacketID;
	UE_LOG(LogTsRepThread, Verbose,
		TEXT("[Reliability][MissingDetector] Committed sent missing report: MissingID=%d RecoveryAge=%.2fs"),
		MissingPacketID, CurrentTime - FirstMissingReportTime);
}

// Client Side.
double FMissingPacketDetector::GetRecoveryAgeSeconds(double NowSeconds) const
{
	if (RecoveryMissingID == 0 || FirstMissingReportTime < 0.0)
	{
		return -1.0;
	}

	return FMath::Max(0.0, ResolveReliabilityNowSeconds(NowSeconds) - FirstMissingReportTime);
}

// Client Side.
void FMissingPacketDetector::Reset()
{
	LastSendTime = 0.0;
	LastReportedMissingID = 0;
	FirstMissingReportTime = -1.0;
	RecoveryMissingID = 0;
	RateHighWaterMark = 0;
	// Drop any pending credit-back slots: after a reset (reconnect / server undo-handshake)
	// the packet-ID stream restarts, so old slots can never be credited and must not linger
	// to be spuriously matched against the new stream's IDs.
	PendingMissingSlots.Empty();
	// Reset the real-time loss gauge too: the packet-ID stream restarts, so old received bits
	// must not be matched against the new stream's IDs (uint16 reuse).
	RealTimeLossBitmap.Empty();
	RealTimeLossHWM = 0;
	RealTimeLossStart = 0;
	RealTimeLossSetBits = 0;
	RealTimeLossAllocatedW = 0;
	bRealTimeLossInitialized = false;
	UE_LOG(LogTsRepThread, Log, TEXT("[Missing PacketID Detector] Missing packet detector reset"));
}

// Client Side. Real-time loss gauge: sliding bitmap window of the last W received-range packet IDs.
// See the members in TsRepThread.h for the design rationale (replaces the cumulative ratio that
// was polluted by the credit-back cap + uint16 wrap).
void FMissingPacketDetector::UpdateRealTimeLossGauge(uint16 PacketID)
{
	if (GMissingRateWindowSlots <= 0)
	{
		return; // gauge disabled
	}
	// Round W down to the largest power of two <= configured. The bitmap index uses (ID & (W-1)),
	// so W must be a power of two. The rounded value is recomputed each call (cheap, branch-free)
	// so a runtime CVar change takes effect without re-alloc gymnastics.
	uint32 W = 1;
	while ((W << 1) <= static_cast<uint32>(GMissingRateWindowSlots)) W <<= 1;
	if (W < 2) W = 2; // need at least 2 slots to be meaningful

	// If the CVar was changed at runtime, the bitmap is sized for the old W -- re-init to avoid
	// out-of-bounds bit indices. Cheap: only fires on the first packet after a change.
	if (bRealTimeLossInitialized && RealTimeLossAllocatedW != static_cast<int32>(W))
	{
		bRealTimeLossInitialized = false;
		RealTimeLossBitmap.Empty();
		RealTimeLossSetBits = 0;
	}

	if (!bRealTimeLossInitialized)
	{
		RealTimeLossBitmap.AddZeroed(static_cast<int32>(W / 8 + 1));
		RealTimeLossAllocatedW = static_cast<int32>(W);
		RealTimeLossHWM = PacketID;
		RealTimeLossStart = PacketID;
		const uint32 Idx = PacketID & (W - 1);
		RealTimeLossBitmap[Idx >> 3] |= static_cast<uint8>(1u << (Idx & 7u));
		RealTimeLossSetBits = 1;
		bRealTimeLossInitialized = true;
		return;
	}

	// Distinguish forward (advance) vs backward (late/OOO) using the overflow threshold, matching
	// the rest of the reliability code. Fwd = (PacketID - HWM) mod 65536; Bwd = (HWM - PacketID) mod 65536.
	const uint16 Fwd = static_cast<uint16>(PacketID - RealTimeLossHWM);
	const uint16 Bwd = static_cast<uint16>(RealTimeLossHWM - PacketID);
	constexpr uint16 kOverflowThreshold = 32768; // half of uint16 range

	const auto SetBit = [&](uint16 ID)
	{
		const uint32 Idx = ID & (W - 1);
		const uint8 Mask = static_cast<uint8>(1u << (Idx & 7u));
		if ((RealTimeLossBitmap[Idx >> 3] & Mask) == 0)
		{
			RealTimeLossBitmap[Idx >> 3] |= Mask;
			++RealTimeLossSetBits;
		}
	};
	const auto ClearBit = [&](uint16 ID)
	{
		const uint32 Idx = ID & (W - 1);
		const uint8 Mask = static_cast<uint8>(1u << (Idx & 7u));
		if ((RealTimeLossBitmap[Idx >> 3] & Mask) != 0)
		{
			RealTimeLossBitmap[Idx >> 3] &= static_cast<uint8>(~Mask);
			--RealTimeLossSetBits;
		}
	};

	if (PacketID == RealTimeLossHWM)
	{
		// Duplicate of the current high-water-mark: already counted. Nothing to do.
		return;
	}

	if (Fwd > 0 && Fwd < kOverflowThreshold)
	{
		// Forward advance by Fwd slots. Slide the window forward: the Fwd IDs that fall out of the
		// left edge are [oldBase, oldBase+Fwd-1] where oldBase = HWM - W + 1. Clearing them also
		// clears the stale bits for the new slots entering on the right (same (ID & (W-1)) indices),
		// so the freshly-skipped range correctly reads as "not received".
		if (static_cast<uint32>(Fwd) >= W)
		{
			// Jump >= window: the whole old window is irrelevant. Reset the bitmap.
			FMemory::Memzero(RealTimeLossBitmap.GetData(), RealTimeLossBitmap.Num());
			RealTimeLossSetBits = 0;
		}
		else
		{
			const uint16 OldBase = static_cast<uint16>(RealTimeLossHWM - static_cast<uint16>(W - 1));
			for (uint16 i = 0; i < Fwd; ++i)
			{
				ClearBit(static_cast<uint16>(OldBase + i));
			}
		}
		// The skipped slots (oldHWM+1 .. newHWM-1) are now unset (missing); mark the new HWM received.
		SetBit(PacketID);
		RealTimeLossHWM = PacketID;
	}
	else if (Bwd > 0 && Bwd < kOverflowThreshold)
	{
		// Backward packet (late / out-of-order). If it is within the window it fills a gap (set its
		// bit -> reduces loss); if it fell behind the window it is "very late" and already counted
		// lost when the window slid past -- ignore.
		if (static_cast<uint32>(Bwd) < W)
		{
			SetBit(PacketID);
		}
	}
	// else: exactly at the overflow threshold (ambiguous wrap) -- ignore, vanishingly rare.
}

// Client Side.
uint8 FMissingPacketDetector::GetRealTimeLossPercent() const
{
	if (!bRealTimeLossInitialized || GMissingRateWindowSlots <= 0)
	{
		return 0;
	}
	uint32 W = 1;
	while ((W << 1) <= static_cast<uint32>(GMissingRateWindowSlots)) W <<= 1;
	if (W < 2) W = 2;
	// Window size = number of IDs in [Base, HWM] = min(streamLength, W). Before the window is full
	// (stream just started) we use the partial length so the gauge does not read ~99% from IDs that
	// were never sent yet.
	const uint16 StreamLen16 = static_cast<uint16>(RealTimeLossHWM - RealTimeLossStart); // wrap: IDs in [Start, HWM]
	const uint32 StreamLen = static_cast<uint32>(StreamLen16) + 1;
	const uint32 Window = (StreamLen < W) ? StreamLen : W;
	if (Window == 0) return 0;
	const uint32 Missing = (Window > static_cast<uint32>(RealTimeLossSetBits)) ? (Window - static_cast<uint32>(RealTimeLossSetBits)) : 0;
	return static_cast<uint8>((Missing * 100) / Window);
}

// Client Side.
void FTsRepRunnable::ProcessObjDataAcknowledgement(const uint16 BunchPacketID, const FNetworkGUID& ActorGUID,
	SIZE_T InDataSize, const uint16 FromDSPort, UObject* AppliedObject)
{
	check(!IsRunningDedicatedServer());
	if (!ActorGUID.IsValid())
	{
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Missing PacketID Detector] Skipping reliable acknowledgement with invalid NetGUID. DSPort[%u] PacketId[%u] DataSize[%llu]."),
			FromDSPort, BunchPacketID, static_cast<uint64>(InDataSize));
		return;
	}
	ITsRepExecObject* Interface = ::IsValid(AppliedObject) ? Cast<ITsRepExecObject>(AppliedObject) : nullptr;
	FTsRepArchive* Archive = Interface ? Interface->GetTsRepArchive() : nullptr;
	const AActor* Actor = Interface
		? (AppliedObject->IsA<AActor>() ? Cast<AActor>(AppliedObject) : AppliedObject->GetTypedOuter<AActor>())
		: nullptr;
	const bool bSelfIsOwner = Actor && Actor->GetLocalRole() == ROLE_AutonomousProxy;
	const bool bPropertyFinishRegistered = Interface && Interface->IsPropertyFinishRegistered();
	const int32 PropertyCount = Archive ? Archive->GetPropertiesCount() : 0;
	const bool bArchiveReady = Archive && bPropertyFinishRegistered && PropertyCount > 0;
	const bool bAllReliableSync = bArchiveReady && Archive->HasAllReliableSync(bSelfIsOwner);
	if (!bAllReliableSync)
	{
		FTsRep::Cache().MarkObjAcked(ActorGUID, false);
		const FString Missing = bArchiveReady
			? FString::Join(Archive->GetMissSyncProperties(bSelfIsOwner), TEXT(", "))
			: TEXT("<object or replication archive not ready>");
		const uint32 ObjectId = AppliedObject ? AppliedObject->GetUniqueID() : 0;
		const uint32 ActorId = Actor ? Actor->GetUniqueID() : 0;
		const bool bCanSendResend = FTsRep::Instance().ClientTsRepNetGUID()->IsNetGUIDRecentlyNotAcked(
			FromDSPort, ActorGUID, FMath::Max(0.0f, GIncompleteReliableResendThrottleSeconds));
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Missing PacketID Detector] Incomplete Obj[Name=%s ActorID=%u ObjectID=%u Class=%s] NetGUID[%llu] DSPort[%u] PacketId[%u] DataSize[%llu] Owner[%s] ArchiveReady[%s] PropertyFinish[%s] PropertyCount[%d] CanRequest[%s] Missing[%s]."),
			*GetNameSafe(AppliedObject), ActorId, ObjectId,
			AppliedObject && AppliedObject->GetClass() ? *AppliedObject->GetClass()->GetName() : TEXT("<null>"),
			ActorGUID.ObjectId, FromDSPort, BunchPacketID, static_cast<uint64>(InDataSize),
			bSelfIsOwner ? TEXT("true") : TEXT("false"),
			bArchiveReady ? TEXT("true") : TEXT("false"),
			bPropertyFinishRegistered ? TEXT("true") : TEXT("false"),
			PropertyCount, bCanSendResend ? TEXT("true") : TEXT("false"), *Missing);
		// The same throttle covers both diagnostics and network requests. Only successful sends
		// start the window, allowing an immediate retry after a socket send failure.
		if (bCanSendResend)
		{
			const int32 BytesSent = ClientSendMessage(Msg_NetGUIDNotAck, ServerPort.Load(), FromDSPort, ActorGUID);
			if (BytesSent > 0)
			{
				FTsRep::Instance().ClientTsRepNetGUID()->ClientNotAcked(FromDSPort, ActorGUID);
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[NetGUID - Client] Requested reliable-property resend for Obj[%s], NetGUID[%llu], Missing[%s], Bytes[%d], DSPort[%u], PacketId[%u]."),
					*GetNameSafe(AppliedObject), ActorGUID.ObjectId, *Missing, BytesSent, FromDSPort, BunchPacketID);
			}
			else
			{
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[NetGUID - Client] Reliable-property resend request send failed. NetGUID[%llu] DSPort[%u] Bytes[%d]."),
					ActorGUID.ObjectId, FromDSPort, BytesSent);
			}
		}
		return;
	}
	if (FTsRep::Cache().MarkObjAcked(ActorGUID) && BunchPacketID > 0)
	{
		UE_LOG(LogTsRepThread, Log,
			TEXT("[ReliableTrace][Client] Reliable properties complete. Obj[Name=%s ActorID=%u ObjectID=%u] NetGUID[%llu] DSPort[%u] PacketId[%u] DataSize[%llu]."),
			*GetNameSafe(AppliedObject),
			Actor ? Actor->GetUniqueID() : 0,
			AppliedObject ? AppliedObject->GetUniqueID() : 0,
			ActorGUID.ObjectId, FromDSPort, BunchPacketID, static_cast<uint64>(InDataSize));
	}
}

bool FTsRepRunnable::ObserveLargeRawGapAndShouldKick(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const int32 InMissingPacketCount,
	const uint16 InMissingPacketID)
{
	if (!GKickOnLargeRawPacketGap || !IsRunningDedicatedServer())
	{
		return false;
	}
	const auto& Clients = FServerBroadcastClientsData::Get();
	const uint64 PrimarySessionToken = Clients.GetPrimarySessionToken(InPlayerUniqueId);
	const uint64 EndpointGeneration = Clients.GetEndpointGeneration(InPlayerUniqueId);
	if (!FTsRep::Cache().IsEndpointRouteActive(InPlayerUniqueId, EndpointGeneration, PrimarySessionToken))
	{
		return false;
	}

	const double Now = FPlatformTime::Seconds();
	const double ObservationWindow = FMath::Max(0.1, static_cast<double>(GLargeRawGapObservationWindowSeconds));
	FLargeRawGapObservation* Observation = LargeRawGapObservations.Find(InPlayerUniqueId);
	if (!Observation)
	{
		Observation = &LargeRawGapObservations.Add(InPlayerUniqueId, FLargeRawGapObservation());
	}
	const bool bHadPreviousObservation = Observation->ConsecutiveReports > 0;
	const uint16 PreviousMissingPacketID = Observation->LastMissingPacketID;
	const uint32 PreviousMissingPacketCount = Observation->LastMissingPacketCount;

	const TsRepClientFlowControl::FRawGapObservationResult ObservationResult =
		TsRepClientFlowControl::ObserveRawGap(
			*Observation,
			PrimarySessionToken,
			InMissingPacketID,
			static_cast<uint32>(FMath::Max(0, InMissingPacketCount)),
			Now,
			ObservationWindow,
			GLargeRawGapKickReportCount,
			GLargeRawGapImmediateKickThreshold);
	if (bHadPreviousObservation && ObservationResult.bRecoveryProgress)
	{
		UE_LOG(LogTsRepThread, Log,
			TEXT("[Reliability][Server] Large raw gap is making recovery progress for Player=%llu: MissingID %d -> %d, MissingCount %d -> %d; resetting no-progress kick streak"),
			InPlayerUniqueId,
			PreviousMissingPacketID,
			InMissingPacketID,
			PreviousMissingPacketCount,
			InMissingPacketCount);
	}

	if (!ObservationResult.bImmediateKick && !ObservationResult.bRepeatedNoProgress)
	{
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Reliability][Server] Large raw gap observed for Player=%llu: Missing=%d MissingID=%d; waiting for another report within %.2fs before kicking"),
			InPlayerUniqueId, InMissingPacketCount, InMissingPacketID, ObservationWindow);
		return false;
	}
	return true;
}

bool FTsRepRunnable::ShouldKickObservedLargeRawGap(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const int32 InMissingPacketCount)
{
	if (!GKickOnLargeRawPacketGap || !IsRunningDedicatedServer())
	{
		return false;
	}
	const auto& Clients = FServerBroadcastClientsData::Get();
	const uint64 PrimarySessionToken = Clients.GetPrimarySessionToken(InPlayerUniqueId);
	const uint64 EndpointGeneration = Clients.GetEndpointGeneration(InPlayerUniqueId);
	if (!FTsRep::Cache().IsEndpointRouteActive(InPlayerUniqueId, EndpointGeneration, PrimarySessionToken))
	{
		return false;
	}
	const FLargeRawGapObservation* Observation = LargeRawGapObservations.Find(InPlayerUniqueId);
	if (!Observation || Observation->PrimarySessionToken != PrimarySessionToken)
	{
		return GLargeRawGapImmediateKickThreshold > 0 &&
			InMissingPacketCount >= GLargeRawGapImmediateKickThreshold;
	}
	const double ObservationWindow = FMath::Max(0.1, static_cast<double>(GLargeRawGapObservationWindowSeconds));
	if (Observation->LastReportSeconds <= 0.0 ||
		FPlatformTime::Seconds() - Observation->LastReportSeconds > ObservationWindow)
	{
		return false;
	}
	return (GLargeRawGapImmediateKickThreshold > 0 &&
		InMissingPacketCount >= GLargeRawGapImmediateKickThreshold) ||
		Observation->ConsecutiveReports >= static_cast<uint32>(FMath::Max(1, GLargeRawGapKickReportCount));
}

void FTsRepRunnable::ClearLargeRawGapObservation(const PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	LargeRawGapObservations.Remove(InPlayerUniqueId);
}

void FTsRepRunnable::KickClientForLargeRawGap(
	const PLAYER_UNIQUE_TYPE InPlayerUniqueId,
	const int32 InMissingPacketCount,
	const uint16 InMissingPacketID)
{
	if (!GKickOnLargeRawPacketGap || !IsRunningDedicatedServer())
	{
		return;
	}
	const auto& Clients = FServerBroadcastClientsData::Get();
	const uint64 PrimarySessionToken = Clients.GetPrimarySessionToken(InPlayerUniqueId);
	const uint64 EndpointGeneration = Clients.GetEndpointGeneration(InPlayerUniqueId);
	if (!FTsRep::Cache().IsEndpointRouteActive(InPlayerUniqueId, EndpointGeneration, PrimarySessionToken)) return;
	if (const uint64* Pending = LargeRawGapKickPending.Find(InPlayerUniqueId);
		Pending && *Pending == PrimarySessionToken) return;
	LargeRawGapKickPending.Add(InPlayerUniqueId, PrimarySessionToken);
	const FString Reason = FString::Printf(
		TEXT("ReliableStream.LargePacketGap(count=%d, missing=%d)"),
		InMissingPacketCount, InMissingPacketID);
	UE_LOG(LogTsRepThread, Error,
		TEXT("[Reliability][Server] Large raw reliable-stream gap for Player=%llu: MissingCount=%d MissingID=%d; closing connection so the client retries from login."),
		InPlayerUniqueId, InMissingPacketCount, InMissingPacketID);

	AsyncTask(ENamedThreads::GameThread,
		[InPlayerUniqueId, PrimarySessionToken, EndpointGeneration, Reason]()
		{
			if (!FTsRep::IsValid() || !FTsRep::Cache().NetDriver)
			{
				return;
			}
			if (UGameNetDriver* Driver = Cast<UGameNetDriver>(FTsRep::Cache().NetDriver))
			{
				if (!FTsRep::Cache().IsEndpointRouteActive(InPlayerUniqueId, EndpointGeneration, PrimarySessionToken)) return;
				Driver->CloseConnectionForPlayer(InPlayerUniqueId, PrimarySessionToken, Reason);
			}
		});
}

// Server Side: Reset client connection when missing packet retry count exceeded
void FTsRepRunnable::RequestClientStreamRestart(PLAYER_UNIQUE_TYPE PlayerId)
{
	IS_TS_REP_THREAD();
	FServerBroadcastClientsData& Clients = FServerBroadcastClientsData::Get();
	const uint64 Generation = Clients.GetEndpointGeneration(PlayerId);
	const uint64 PrimaryToken = Clients.GetPrimarySessionToken(PlayerId);
	if (!FTsRep::Cache().IsEndpointRouteActive(PlayerId, Generation, PrimaryToken)) return;
	if (const FPendingStreamRestart* Pending = PendingStreamRestarts.Find(PlayerId))
	{
		if (Pending->Generation == Generation && Pending->PrimaryToken == PrimaryToken) return;
	}
	PendingStreamRestarts.Add(PlayerId, {Generation, PrimaryToken});
	// Keep the old route accepted so in-flight C->S RPCs can still execute and
	// receive ACKs before the client requests its fresh proof. UndoHandshake would
	// block those ACKs and its legacy two-byte Hello is ignored by current clients.
	// TickClientStreamRestarts uses the existing session-stamped re-proof control.
	Clients.ClearCachedRawData(PlayerId);
	DeferredRawResendMap.Remove(PlayerId);
	DeferredDividedResendMap.Remove(PlayerId);
	// Do NOT restart IDs here. FServerSideClientInfo::Reset does so only when a
	// new proven endpoint generation is installed, after the client proof reset.
	PUSH_3_PARAMS_OBJ_PLAYER_THREADS(C_ResendObjsToOwner, PlayerId, Generation, PrimaryToken);
}

void FTsRepRunnable::TickClientStreamRestarts()
{
	IS_TS_REP_THREAD();
	FServerBroadcastClientsData& Clients = FServerBroadcastClientsData::Get();
	for (auto It = PendingStreamRestarts.CreateIterator(); It; ++It)
	{
		const auto* Client = Clients.ServerBroadcastClients.Find(It.Key());
		uint64 WireSession = 0;
		if (!Client || !FTsRep::Cache().TryGetActiveEndpointWireSessionId(It.Key(),
			It.Value().Generation, It.Value().PrimaryToken, WireSession))
		{
			It.RemoveCurrent();
			continue;
		}
		// Already session-bound and throttled. A lost control frame is retried here;
		// a successor route cannot inherit this request. No new wire message is added.
		SendWatermarkMismatchError((*Client)->GetEndpoint(), FTsRep::Cache().DSPort,
			FTsRep::Cache().ServerWatermark.Load(), WireSession, It.Key());
	}
}

void FTsRepRunnable::ResetClientConnection(PLAYER_UNIQUE_TYPE InPlayerUniqueId, uint16 InPendingMissingPacketID, int32 InRetryCount)
{
	RequestClientStreamRestart(InPlayerUniqueId);
	UE_LOG(LogTsRepThread, Warning, TEXT("%s [RawData] PacketID[%d] for Player[%llu] missing after %d retries; requesting proven stream restart."),
		*ThreadName, InPendingMissingPacketID, InPlayerUniqueId, InRetryCount);
}

void FTsRepRunnable::ResetClientObjDataStreamOnTravel(PLAYER_UNIQUE_TYPE InPlayerUniqueId)
{
	// Runs on the Main rep thread (routed via C_ResetClientObjDataStreamOnTravel -> ERepFun_Main).
	if (InPlayerUniqueId == 0)
	{
		return;
	}

	// Only act on a player we still have a live broadcast entry for (i.e. a genuine seamless travel
	// on the persistent connection, not a stale/disconnected id).
	if (!FServerBroadcastClientsData::Get().Contains(InPlayerUniqueId))
	{
		return;
	}

	// 1. Drop cached raw packets so the reliability missing-packet loop can no longer resend
	//    pre-travel obj-specific packets (they reference the old world's NetGUIDs). Capture the
	//    count first so the metric records how many stale packets this reset actually purged.
	const int32 PurgedCount = FServerBroadcastClientsData::Get().GetCachedRawDataCount(InPlayerUniqueId);
	FServerBroadcastClientsData::Get().ClearCachedRawData(InPlayerUniqueId);

	// 2. Drop any deferred resend tasks already queued for this player.
	DeferredRawResendMap.Remove(InPlayerUniqueId);
	DeferredDividedResendMap.Remove(InPlayerUniqueId);
	CachedPlayerMissingDividedPackets.Remove(InPlayerUniqueId);

	// 3. Request a proven stream restart. IDs stay unchanged until the new route is installed.
	RequestClientStreamRestart(InPlayerUniqueId);

	// 4. Reset missing-packet stats so post-travel accounting starts fresh.
	PlayerMissingPacketStatsMap.Remove(InPlayerUniqueId);

	// Metrics: count the reset and the stale packets it purged (live-ops dashboard / SerializeStats).
	STAT_ADDITION(NumObjDataStreamResetOnTravel, 1);
	if (PurgedCount > 0)
	{
		STAT_ADDITION(NumObjDataStreamResetPacketsPurged, PurgedCount);
	}

	FString Ip;
	uint16 Port;
	FTsRepUtils::GetIPAndPortFromUniqueNumber(InPlayerUniqueId, Ip, Port);
	UE_LOG(LogTsRepThread, Warning,
		TEXT("%s [SeamlessTravel] Reset obj-data reliable stream for Player[%llu](%s:%u): purged %d cached raw packets + cleared pending resends + requested proven stream restart. Pre-travel obj-specific packets will no longer drain or resend."),
		*ThreadName, InPlayerUniqueId, *Ip, Port, PurgedCount);
}

void FTsRepRunnable::ProcessMissingBunchPacketIdCheck(uint16 InDividedPacketID, uint16 BunchPacketID, uint16 BunchDataSize, EServerRawDataType RawDataType)
{
	// Live receive and periodic recovery run on Main. Offline replay inspection does not
	// enter this path; profile counters and PacketIDManager therefore have one owner.
	IS_TS_REP_THREAD();
	check(this == FTsRep::Thread()[ERepFun_Main]);
	PacketIDManager.ObserveObjResyncWorldEpoch(FTsRep::Cache().ClientWorldEpoch.Load());
	bool bMissingBunchPacketID = false;
	// Per-session reliability state lives on PacketIDManager so it resets
	// across reconnects (was previously `static thread_local` and leaked
	// state because the client thread persists across sessions).
	double& LastPeriodicCheckTime = PacketIDManager.LastPeriodicCheckTime;
	double& FirstCallTime = PacketIDManager.FirstCallTime;
	double CurrentTime = FPlatformTime::Seconds();
	if (FirstCallTime < 0.0)
	{
		FirstCallTime = CurrentTime;
		UE_LOG(LogTsRepThread, Log,
			TEXT("[Reliability][Client] First call registered. Effective settings: ProactiveMissingCheckDelay=%.1fs SendMissingPacketIdDelta=%.1fs. BunchPacketID=%d DividedPacketID=%d"),
			GFirstMissingCheckDelaySeconds, GSendMissingPacketIdDeltaSeconds, BunchPacketID, InDividedPacketID);
	}
	const bool bStartupDelayElapsed = (CurrentTime - FirstCallTime) >= GFirstMissingCheckDelaySeconds;
	if (!bStartupDelayElapsed)
	{
		UE_LOG(LogTsRepThread, Verbose,
			TEXT("[Reliability][Client] Proactive missing-check delay active: %.2fs elapsed / %.2fs required (%.1fs remaining); directly observed gaps still send immediately"),
			CurrentTime - FirstCallTime, GFirstMissingCheckDelaySeconds,
			GFirstMissingCheckDelaySeconds - (CurrentTime - FirstCallTime));
	}
	bool bShouldSendPeriodicCheck = bStartupDelayElapsed && (CurrentTime - LastPeriodicCheckTime) > GSendMissingPacketIdDeltaSeconds;
	if (BunchPacketID > 0)
	{
		// A reassembled divided datagram still carries ordinary raw BunchPacketIDs. Track that inner
		// stream independently from the outer DividedPacketID; otherwise a resent raw packet can be
		// decoded but never advance CachedLastPacketID, leaving the reliable stream permanently stuck.
		auto ProcessResult = PacketIDManager.ProcessPacket(
			BunchPacketID, FTsRep::Cache().CachedLastPacketID.Load(), CurrentTime);

		// Surface reliability metric deltas onto ClientProfileInfo so they reach
		// ClientProfileInfo_GameThread and the WS dashboard.
		auto& MainClientProfileInfo = FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo;
		MainClientProfileInfo.GapEventCount               += ProcessResult.GapEvents;
		MainClientProfileInfo.LargeGapEventCount          += ProcessResult.LargeGapEvents;
		MainClientProfileInfo.OutOfOrderResentReceiveCount += ProcessResult.OutOfOrderReceives;
		MainClientProfileInfo.DeadlockPreventionCount     += ProcessResult.DeadlockPreventionEvents;
		// Packet-missing-rate numerator/denominator (raw BunchPacketID stream only).
		MainClientProfileInfo.ExpectedPacketCount         += ProcessResult.ExpectedSlots;
		MainClientProfileInfo.MissingPacketCount          += ProcessResult.MissingSlots;
		// Real-time sliding-window loss gauge (absolute 0..100, not a delta). Updated per packet
		// inside ProcessPacket -> CheckForMissingPackets -> UpdateRealTimeLossGauge. Uplinked as an
		// absolute gauge; the server takes the max across clients for the dashboard.
		MainClientProfileInfo.RealTimeLossPercent         = PacketIDManager.GetRealTimeLossPercent();
		// Credit back slots that were booked as missing on an earlier forward jump but have
		// now arrived (late / out-of-order / resend). Floor at 0: MissingPacketCount is a
		// cumulative uint64 and the reliability uplink ships deltas with an underflow guard
		// (see ClientSendReliabilityReport), so shrinking it here is wire-safe and only ever
		// makes the reported rate more accurate — never negative on the server side.
		if (ProcessResult.RecoveredSlots > 0)
		{
			MainClientProfileInfo.MissingPacketCount =
				(MainClientProfileInfo.MissingPacketCount > ProcessResult.RecoveredSlots)
					? (MainClientProfileInfo.MissingPacketCount - ProcessResult.RecoveredSlots)
					: 0;
		}

		UE_LOG(LogTsRepThread, Verbose,
			TEXT("[Reliability][Client] Received BunchPacketID=%d CachedLastPacketID=%d | ShouldUpdate=%s ShouldSendMissing=%s MissingID=%d"),
			BunchPacketID, FTsRep::Cache().CachedLastPacketID.Load(),
			ProcessResult.bShouldUpdateCachedID ? TEXT("YES") : TEXT("NO"),
			ProcessResult.bShouldSendMissingReport ? TEXT("YES") : TEXT("NO"),
			ProcessResult.MissingPacketID);


		// A directly observed forward gap is reactive and bypasses the proactive startup gate. The
		// later packet proves the stream is active; suppressing this NAK can deadlock if it is the last
		// packet received before the network goes quiet.
		if (ProcessResult.bShouldSendMissingReport)
		{
			if (!bStartupDelayElapsed)
			{
				UE_LOG(LogTsRepThread, Log, TEXT("[Missing PacketID Detector] GAP DETECTED for PacketID %d during proactive startup delay (%.1fs / %.1fs); sending reactive NAK immediately."),
					ProcessResult.MissingPacketID, CurrentTime - FirstCallTime, GFirstMissingCheckDelaySeconds);
			}
			if (FTsRep::Thread()[ERepFun_Main]->ClientSendMessage(
				Msg_RawDataPacketIDMissingCheck,
				FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
				ProcessResult.MissingPacketID) > 0)
			{
				PacketIDManager.MarkMissingReportSent(ProcessResult.MissingPacketID, CurrentTime);
				if (PacketIDManager.FirstSkippedRawID == ProcessResult.MissingPacketID)
				{
					PacketIDManager.LastSkippedRawRequestTime = CurrentTime;
				}
				bMissingBunchPacketID = true;
				++FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.RequestMissingPacketIdCount;

				UE_LOG(LogTsRepThread, Warning, TEXT("[Missing PacketID Detector] === GAP DETECTED - Sent missing packet check for PacketID: %d ==="),
					ProcessResult.MissingPacketID);

				// Update periodic check timer to avoid duplicate sends
				LastPeriodicCheckTime = CurrentTime;
			}
		}
		// Check if discontinuity detector found historical gaps.
		// Also suppressed during the startup delay window.
		else if (ProcessResult.bDiscontinuityRequestMissing &&
			TsRepPacketSeq::Diff(FTsRep::Cache().CachedLastPacketID.Load(), ProcessResult.DiscontinuityMissingPacketID) > 0)
		{
			if (!bStartupDelayElapsed)
			{
				UE_LOG(LogTsRepThread, Log, TEXT("[Missing PacketID Detector] DISCONTINUITY for PacketID %d but startup delay not elapsed (%.1fs / %.1fs), suppressing send."),
					ProcessResult.DiscontinuityMissingPacketID, CurrentTime - FirstCallTime, GFirstMissingCheckDelaySeconds);
			}
			else if (FTsRep::Thread()[ERepFun_Main]->ClientSendMessage(
				Msg_RawDataPacketIDMissingCheck,
				FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
				ProcessResult.DiscontinuityMissingPacketID) > 0)
			{
				PacketIDManager.MarkDiscontinuityRequestSent(ProcessResult.DiscontinuityMissingPacketID);
				bMissingBunchPacketID = true;
				++FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.RequestMissingPacketIdCount;

				UE_LOG(LogTsRepThread, Warning, TEXT("[Missing PacketID Detector] === DISCONTINUITY DETECTED - Sent missing packet check for PacketID: %d ==="),
					ProcessResult.DiscontinuityMissingPacketID);

				// Update periodic check timer to avoid duplicate sends
				LastPeriodicCheckTime = CurrentTime;
			}
		}

		// Update cached packet ID
		if (ProcessResult.bShouldUpdateCachedID)
		{
			uint16 OldCachedID = FTsRep::Cache().CachedLastPacketID.Load();
			FTsRep::Cache().CachedLastPacketID = ProcessResult.NewCachedID;

			UE_LOG(LogTsRepThread, Verbose, TEXT("[Missing PacketID Detector] Updated CachedLastPacketID from %d to %d"),
				OldCachedID, ProcessResult.NewCachedID);
		}
		else
		{
			UE_LOG(LogTsRepThread, Warning, TEXT("[Missing PacketID Detector] Cache update BLOCKED - keeping CachedLastPacketID at %d (received packet %d)"),
				FTsRep::Cache().CachedLastPacketID.Load(), BunchPacketID);
		}
	}
	if (TsRepPacketSeq::IsValid(InDividedPacketID))
	{
// Divided-packet loss detection tracks the last reported missing ID to avoid duplicate
// reports. PacketIDManager owns the state and clears it in Reset() (reconnect/UndoHandshake).
		PacketIDManager.ObserveSkippedPacket(InDividedPacketID, true);
		uint16& LastReportedDividedMissingID = PacketIDManager.LastReportedDividedMissingID;
		TSet<uint16>& ReceivedDividedPacketIDsAhead = PacketIDManager.ReceivedDividedPacketIDsAhead;
		auto& MainClientProfileInfo = FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo;
		auto RequestDividedMissing = [&](const uint16 MissingDividedPacketID)
		{
			if (LastReportedDividedMissingID == MissingDividedPacketID)
			{
				return;
			}
			if (FTsRep::Thread()[ERepFun_Main]->ClientSendMessage(
				Msg_DividedPacketIDMissing,
				FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
				MissingDividedPacketID) > 0)
			{
				LastReportedDividedMissingID = MissingDividedPacketID;
				PacketIDManager.LastDividedRequestTime = CurrentTime;
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[Reliability][Client][Divided] >>> Sent Msg_DividedPacketIDMissing for ID %d"),
					MissingDividedPacketID);
			}
			else
			{
				UE_LOG(LogTsRepThread, Error,
					TEXT("[Reliability][Client][Divided] FAILED to send Msg_DividedPacketIDMissing for ID %d"),
					MissingDividedPacketID);
			}
		};

		const uint16 ExpectedDivided = TsRepPacketSeq::Next(FTsRep::Cache().CachedLastDividedPacketID.Load());
		const int32 ForwardDistance = TsRepPacketSeq::Diff(ExpectedDivided, InDividedPacketID);
		const bool bIsForwardGap = ForwardDistance > 0;
		if (bIsForwardGap)
		{
			const uint32 GapSize = ForwardDistance;
			bool bAlreadyReported = (LastReportedDividedMissingID == ExpectedDivided);
			ReceivedDividedPacketIDsAhead.Add(InDividedPacketID);
			++MainClientProfileInfo.GapEventCount;

			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Client][Divided] GAP detected: expected DividedPacketID=%d, received=%d (gap=%d) AlreadyReported=%s"),
				ExpectedDivided, InDividedPacketID, GapSize, bAlreadyReported ? TEXT("YES") : TEXT("NO"));

			if (GapSize < static_cast<uint32>(FMath::Max(1, GLargePacketGapThreshold))) RequestDividedMissing(ExpectedDivided);

// Force the cache forward across a large gap to prevent a permanent stall, matching the
// bIsLargeGap logic used by normal packets.
			if (GapSize >= static_cast<uint32>(FMath::Max(1, GLargePacketGapThreshold)))
			{
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[Reliability][Client][Divided] Large gap (%d > %d) - forcing CachedLastDividedPacketID advance from %d to %d to prevent deadlock"),
					GapSize, GLargePacketGapThreshold, FTsRep::Cache().CachedLastDividedPacketID.Load(), InDividedPacketID);
				PacketIDManager.RecordSkippedRange(ExpectedDivided,
					InDividedPacketID == 1 ? uint16(TsRepPacketSeq::Period) : uint16(InDividedPacketID - 1), true);
				for (uint16 Received : ReceivedDividedPacketIDsAhead) PacketIDManager.ObserveSkippedPacket(Received, true);
				FTsRep::Cache().CachedLastDividedPacketID = InDividedPacketID;
				LastReportedDividedMissingID = 0;
				ReceivedDividedPacketIDsAhead.Empty();
				++MainClientProfileInfo.LargeGapEventCount;
			}
		}
		else if (ForwardDistance == 0)
		{
// An in-order packet arrived: advance the cache normally and clear missing-packet tracking.
			if (LastReportedDividedMissingID > 0)
			{
				UE_LOG(LogTsRepThread, Log,
					TEXT("[Reliability][Client][Divided] SEQUENCE RESTORED: DividedPacketID %d received in order - resetting missing report tracking (was waiting for %d)"),
					InDividedPacketID, LastReportedDividedMissingID);
				LastReportedDividedMissingID = 0;
			}
			else
			{
				UE_LOG(LogTsRepThread, VeryVerbose,
					TEXT("[Reliability][Client][Divided] Sequential DividedPacketID %d OK (last=%d) - advancing cache"),
					InDividedPacketID, FTsRep::Cache().CachedLastDividedPacketID.Load());
			}
			FTsRep::Cache().CachedLastDividedPacketID = InDividedPacketID;
			ReceivedDividedPacketIDsAhead.Remove(InDividedPacketID);
			int32 CoalescedAheadCount = 0;
			while (ReceivedDividedPacketIDsAhead.Remove(
				TsRepPacketSeq::Next(FTsRep::Cache().CachedLastDividedPacketID.Load())) > 0)
			{
				FTsRep::Cache().CachedLastDividedPacketID =
					TsRepPacketSeq::Next(FTsRep::Cache().CachedLastDividedPacketID.Load());
				++CoalescedAheadCount;
			}
			if (CoalescedAheadCount > 0)
			{
				UE_LOG(LogTsRepThread, Log,
					TEXT("[Reliability][Client][Divided] Coalesced %d previously received envelope(s); outer cache now %d"),
					CoalescedAheadCount, FTsRep::Cache().CachedLastDividedPacketID.Load());
			}
			if (ReceivedDividedPacketIDsAhead.Num() > 0)
			{
				const uint16 NextMissingDividedPacketID =
					TsRepPacketSeq::Next(FTsRep::Cache().CachedLastDividedPacketID.Load());
				++MainClientProfileInfo.GapEventCount;
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[Reliability][Client][Divided] Earlier gap partially closed but %d ahead envelope(s) remain; requesting next missing ID %d"),
					ReceivedDividedPacketIDsAhead.Num(), NextMissingDividedPacketID);
				RequestDividedMissing(NextMissingDividedPacketID);
			}
		}
		else
		{
// The ID is below the expected value (out of order or resent); do not update the cache.
			if (GClientBandwidthProfileEnabled)
			{
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[Reliability][Client][Divided] OUT-OF-ORDER/RESENT DividedPacketID %d (expected=%d, last=%d) - cache update suppressed"),
					InDividedPacketID, ExpectedDivided, FTsRep::Cache().CachedLastDividedPacketID.Load());
				++MainClientProfileInfo.OutOfOrderResentReceiveCount;
			}
		}
	}

	// Validate age, attempts and serial distance before any skipped-gap send.
	const uint16 RawSkipped = PacketIDManager.PrepareSkippedRequest(false, FTsRep::Cache().CachedLastPacketID.Load(), CurrentTime);
	if (RawSkipped != 0 && ClientSendMessage(Msg_RawDataPacketIDMissingCheck, ServerPort.Load(), RawSkipped) > 0)
	{
		++ClientProfileInfo.RequestMissingPacketIdCount;
	}
	const uint16 DividedSkipped = PacketIDManager.PrepareSkippedRequest(true, FTsRep::Cache().CachedLastDividedPacketID.Load(), CurrentTime);
	if (DividedSkipped != 0)
	{
		ClientSendMessage(Msg_DividedPacketIDMissing, ServerPort.Load(), DividedSkipped);
	}
	else if (PacketIDManager.LastReportedDividedMissingID != 0 &&
		CurrentTime - PacketIDManager.LastDividedRequestTime > GSendMissingPacketIdDeltaSeconds)
	{
		if (ClientSendMessage(Msg_DividedPacketIDMissing, ServerPort.Load(), PacketIDManager.LastReportedDividedMissingID) > 0)
		{
			PacketIDManager.LastDividedRequestTime = CurrentTime;
		}
	}

	ClientTickObjResync(CurrentTime);

	// Send periodic missing packet check (every N seconds).
	// bShouldSendPeriodicCheck already incorporates the startup delay guard above.
// Send CachedLastPacketID+1, the next expected packet, rather than CachedLastPacketID.
// The server resends [MissingID, ServerCurrentID]. If we send an ID already received,
// the server includes it in the resend range and does unnecessary work.
// Send only when MissingDetector has an unconfirmed gap. Use GSendMissingPacketIdDeltaSeconds
// as the timeout; if no resend arrives by then, assume the report was lost and retry it.
	if (bShouldSendPeriodicCheck && FTsRep::Cache().CachedLastPacketID.Load() > 0
		&& PacketIDManager.ShouldRetryMissingReport(GSendMissingPacketIdDeltaSeconds))
	{
		const uint16 ExpectedNextPacketID = TsRepPacketSeq::Next(FTsRep::Cache().CachedLastPacketID.Load());
		UE_LOG(LogTsRepThread, Log,
			TEXT("[Reliability][Client] Periodic check triggered: CachedLastPacketID=%d ExpectedNext=%d (interval=%.2fs elapsed since last check=%.2fs)"),
			FTsRep::Cache().CachedLastPacketID.Load(), ExpectedNextPacketID,
			GSendMissingPacketIdDeltaSeconds, CurrentTime - LastPeriodicCheckTime);
		if (FTsRep::Thread()[ERepFun_Main]->ClientSendMessage(
			Msg_RawDataPacketIDMissingCheck,
			FTsRep::Thread()[ERepFun_Main]->ServerPort.Load(),
			ExpectedNextPacketID) > 0)
		{
			PacketIDManager.MarkMissingReportSent(ExpectedNextPacketID, CurrentTime);
			++FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.RequestMissingPacketIdCount;

			UE_LOG(LogTsRepThread, Log,
				TEXT("[Reliability][Client] >>> PERIODIC CHECK sent: ExpectedNextPacketID=%d TotalRequestCount=%llu"),
				ExpectedNextPacketID,
				FTsRep::Thread()[ERepFun_Main]->ClientProfileInfo.RequestMissingPacketIdCount);

			LastPeriodicCheckTime = CurrentTime;
		}
		else
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Client] Periodic check FAILED to send for ExpectedNextPacketID=%d"),
				ExpectedNextPacketID);
		}
	}


	uint64& BunchDataSizeSum = PacketIDManager.BunchDataSizeSum;
	BunchDataSizeSum += BunchDataSize;

	// Log reception status
	if (BunchPacketID > 0)
	{
		if (bMissingBunchPacketID)
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Missing PacketID Detector] ! Reliable BunchPacketID[%d] RawDataType[%s] BunchDataSize[%d] received with missing. Accumulate[%s]."),
				BunchPacketID, *UEnum::GetValueAsString(RawDataType), BunchDataSize, *FormatDataSize(BunchDataSizeSum));
		}
		else if (GIsTsRepThreadDebugEnabled)
		{
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Missing PacketID Detector] Reliable BunchPacketID[%d] RawDataType[%s] BunchDataSize[%d] received. Accumulate[%s]."),
				BunchPacketID, *UEnum::GetValueAsString(RawDataType), BunchDataSize, *FormatDataSize(BunchDataSizeSum));
		}
	}
}

// Admission and every deferred drain must use the same packet range. Traffic
// generated while a report waits for its work budget is outside that report.
namespace TsRepClientFlowControl
{
	FRecoveryCursor CaptureReportedRawGap(uint16 ServerCurrentPacketID, uint16 MissingPacketID)
	{
		FRecoveryCursor Report;
		Report.Begin(ServerCurrentPacketID, MissingPacketID);
		return Report;
	}
}

void FTsRepRunnable::HandleRawDataPacketIDMissingCheck(FTsRepReader& TsRepReader, PLAYER_UNIQUE_TYPE OutUniquePlayerId)
{
	// [ReliabilityCostProfile] Time the whole handler including the guard chain and the pre-check loop.
	// A scope guard (not manual start/stop) because this function returns early from several guards;
	// each of those exits still needs to be accounted or the measurement would under-report the
	// cheap-reject cases, which are the majority when a guard is filtering reports.
	const bool bRelCostProfile = GReliabilityCostProfileEnable != 0;
	FRelCostScope RelScope_Handler(&RelCostMissingReportThisTickMs, bRelCostProfile);
	if (bRelCostProfile)
	{
		++RelOpsMissingReportThisTick;
	}

	uint16 MissingRawDataPacketID;
	TsRepReader << MissingRawDataPacketID;
	const uint16 ServerCurrentPacketID = FTsRep::Instance().GetPacketId(OutUniquePlayerId);
	const auto Report = TsRepClientFlowControl::CaptureReportedRawGap(ServerCurrentPacketID, MissingRawDataPacketID);
	UE_LOG(LogTsRepThread, Warning,
		TEXT("[Reliability][Server] Received Msg_RawDataPacketIDMissingCheck from Player=%llu: MissingID=%d ServerCurrentID=%d (gap from missing=%u)"),
		OutUniquePlayerId, MissingRawDataPacketID, ServerCurrentPacketID,
		Report.Total);
	if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(OutUniquePlayerId))
	{
		UE_LOG(LogTsRepThread, Warning, TEXT("%s [RawData] PacketID[%d] for Player[%llu] is Missing."),
			*ThreadName,
			MissingRawDataPacketID,
			OutUniquePlayerId);
	}
	if (IsTriggerEnabled(ERepFun_Connections))
	{
		if (auto HandshakeFinishElapsedSeconds = FServerBroadcastClientsData::Get().GetHandshakeFinishElapsedSeconds(OutUniquePlayerId);
			HandshakeFinishElapsedSeconds < GHandshakeFinishRetryDelay)
		{
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Server] GUARD: Handshake just finished %.2fs ago (threshold=%.2fs) for Player=%llu - deferring resend of MissingID=%d"),
				HandshakeFinishElapsedSeconds, GHandshakeFinishRetryDelay, OutUniquePlayerId, MissingRawDataPacketID);
			STAT_ADDITION(NumMissingReportsIgnored, 1);
			return;
		}

// Ignore this report when the last server send is newer than the threshold. The packet
// may still be in transit, and an early report would cause an unnecessary resend.
		if (const double* LastSentTime = PlayerLastPacketSentTimeMap.Find(OutUniquePlayerId))
		{
			const double ElapsedSinceLastSend = FPlatformTime::Seconds() - *LastSentTime;
			if (ElapsedSinceLastSend < GRawMissingIgnoreIfRecentSendSeconds)
			{
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[Reliability][Server] IGNORE: Last packet sent to Player=%llu only %.2fs ago (threshold=%.2fs) - MissingID=%d report too early, ignoring"),
					OutUniquePlayerId, ElapsedSinceLastSend, GRawMissingIgnoreIfRecentSendSeconds, MissingRawDataPacketID);
				STAT_ADDITION(NumMissingReportsIgnored, 1);
				return;
			}
		}

		// Pre-check runs immediately: detect reset conditions before committing to a deferred resend.
		const int32 MissingPacketCount = static_cast<int32>(Report.Total);
        const int32 PreCheckLimit = FMath::Clamp(GMissingReportPreCheckCap, 1, 128);
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Reliability][Server] Generated %d missing PacketIDs to resend for Player=%llu (MissingStart=%d, ServerCurrent=%d, limit=%d)"),
			MissingPacketCount, OutUniquePlayerId, MissingRawDataPacketID,
			ServerCurrentPacketID, GRawDataMissingCountLimitation);
		if (MissingPacketCount == 0)
		{
// MissingID is beyond the server's current ID, so the client has already caught up and
// no resend is needed.
			ClearLargeRawGapObservation(OutUniquePlayerId);
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Reliability][Server] No missing packets to resend for Player=%llu (MissingStart=%d > ServerCurrent=%d) - ignoring"),
				OutUniquePlayerId, MissingRawDataPacketID, ServerCurrentPacketID);
			STAT_ADDITION(NumMissingReportsIgnored, 1);
			return;
		}
		// This is a recovery-backlog limit, not proof of the cause of packet loss. Terminate
		// a badly lagging stream so the player can obtain a fresh initial state at login.
		if (TsRepClientFlowControl::ShouldKickForRawGap(GKickOnLargeRawPacketGap, MissingPacketCount, GLargePacketGapThreshold))
		{
			if (ObserveLargeRawGapAndShouldKick(OutUniquePlayerId, MissingPacketCount, MissingRawDataPacketID))
			{
				FPlayerMissingPacketStats& Stats = PlayerMissingPacketStatsMap.FindOrAdd(OutUniquePlayerId);
				++Stats.MissingEventCount;
				KickClientForLargeRawGap(OutUniquePlayerId, MissingPacketCount, MissingRawDataPacketID);
				return;
			}
		}
		else
		{
			ClearLargeRawGapObservation(OutUniquePlayerId);
		}
// All guards passed. Put this report in the deferred queue and count it as accepted.
		STAT_ADDITION(NumMissingReportsReceived, 1);
		if (MissingPacketCount > 0)
		{
			bool bCheckFailed = false;
			if (MissingPacketCount > GRawDataMissingCountLimitation)
			{
				bCheckFailed = true;
				UE_LOG(LogTsRepThread, Error,
					TEXT("[Reliability][Server] *** RESET TRIGGER: Too many missing PacketIDs %d > limit %d for Player=%llu - will reset connection"),
					MissingPacketCount, GRawDataMissingCountLimitation, OutUniquePlayerId);
				if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(OutUniquePlayerId))
				{
					EnsureAlwaysMsgf(0, TEXT("BunchPacket Id for %d going to Resets, Too many Missing Packet IDs [%d > %d]."), MissingRawDataPacketID, MissingPacketCount, GRawDataMissingCountLimitation);
				}
			}
			else
			{
				SIZE_T OutRawDataSize = 0;
				int32 OutRetryCount = 0;
				EServerRawDataType RawDataType = EServerRawDataType::DataType_None;
				int32 PreCheckIter = 0;
				// [ReliabilityCostProfile] Time the pre-check loop separately. This is the site the
				// fairness cap (tsrep.MissingReportPreCheckCap) was added to bound, so measuring it in
				// isolation shows whether that cap is still needed and what it is actually saving.
				// Timed as a whole loop rather than per iteration to keep probe overhead bounded under
				// heavy loss. Note this cost is a SUBSET of RelCostMissingReportThisTickMs (the enclosing
				// handler scope), so the summary reports it as a nested breakdown, never added on top.
				FRelCostScope RelScope_PreCheck(&RelCostPreCheckThisTickMs, bRelCostProfile);
				for (int32 MissingIndex = 0; MissingIndex < MissingPacketCount; ++MissingIndex)
				{
					// Fairness cap: this pre-check fetches every packet in the missing range solely to
					// detect a retry-limit-exceeded packet early. Under heavy loss that is thousands of
					// fetches per report on the receive thread. The deferred-execute path re-validates
					// the retry limit per packet, so capping here only defers the (rare) retry-limit
					// reset to execute time; the count-limit reset above is unaffected.
					if (++PreCheckIter > PreCheckLimit)
					{
						STAT_ADDITION(NumMissingReportPreCheckCapped, 1);
						// Per-cap: downgraded Log -> Verbose. The cap engagement count is captured in
						// STAT NumMissingReportPreCheckCapped (dashboard), so the per-report line is
						// redundant and fired ~44k times this session. Re-enable with Verbose.
						UE_LOG(LogTsRepThread, Verbose,
							TEXT("[Reliability][Server] Pre-check cap reached (%d) for Player=%llu -- remaining %d/%d packets will be retry-limit-validated at deferred-execute time."),
							PreCheckLimit, OutUniquePlayerId,
							MissingPacketCount - PreCheckLimit, MissingPacketCount);
						break;
					}
                    const uint16 PendingMissingPacketID = TsRepClientFlowControl::MissingPacketAt(MissingRawDataPacketID, MissingIndex);
					if (bRelCostProfile)
					{
						// Count every attempted pre-check fetch (hit or miss) -- the miss path is the
						// "already evicted" case and is just as much work to discover.
						++RelOpsPreCheckFetchThisTick;
					}
					if (TArray<uint8> OutData = FServerBroadcastClientsData::Get().FetchCachedRawData(OutUniquePlayerId, RawDataType, PendingMissingPacketID, OutRawDataSize, OutRetryCount);
						OutData.Num() > 0)
					{
						if (OutRetryCount + 1 > GRawDataMissingRetryCountLimitation)
						{
							bCheckFailed = true;
							UE_LOG(LogTsRepThread, Error,
								TEXT("[Reliability][Server] *** RESET TRIGGER: PacketID=%d for Player=%llu exceeded retry limit (RetryCount=%d > limit=%d) - will reset connection"),
								PendingMissingPacketID, OutUniquePlayerId, OutRetryCount + 1, GRawDataMissingRetryCountLimitation);
							if (LOG_DEBUG_ENABLE_WITH_UNIQUE_PLAYER_ID(OutUniquePlayerId))
							{
								EnsureAlwaysMsgf(0, TEXT("BunchPacket Id for %d going to Resets, Too many Retry Counts [%d > %d]."), MissingRawDataPacketID, OutRetryCount + 1, GRawDataMissingRetryCountLimitation);
							}
							break;
						}
						else
						{
							// Per-packet: downgraded Log -> Verbose. This fired up to
							// GMissingReportPreCheckCap times per missing-report and, under heavy
							// loss with tens of thousands of reports, produced the dominant log
							// flood (~1 GB). The retry-limit reset it detects is re-validated at
							// deferred-execute time; the count is NOT separately stat'd. Re-enable
							// with -logTsRepThread=Verbose.
							UE_LOG(LogTsRepThread, Verbose,
								TEXT("[Reliability][Server] Pre-check OK: PacketID=%d RetryCount=%d/%d DataSize=%llu for Player=%llu"),
								PendingMissingPacketID, OutRetryCount + 1, GRawDataMissingRetryCountLimitation, OutRawDataSize, OutUniquePlayerId);
						}
					}
					else
					{
						// Per-packet: downgraded Warning -> Verbose (same flood source as Pre-check OK).
						UE_LOG(LogTsRepThread, Verbose,
							TEXT("[Reliability][Server] Pre-check: PacketID=%d NOT FOUND in cache for Player=%llu (may have already been evicted)"),
							PendingMissingPacketID, OutUniquePlayerId);
					}
				}
			}
			if (bCheckFailed)
			{
				FPlayerMissingPacketStats& Stats = PlayerMissingPacketStatsMap.FindOrAdd(OutUniquePlayerId);
				++Stats.MissingEventCount;
				++Stats.ConnectionResetCount;
				UE_LOG(LogTsRepThread, Warning, TEXT("%s %s"),
					*ThreadName, *Stats.ToString(OutUniquePlayerId));
				ResetClientConnection(OutUniquePlayerId, MissingRawDataPacketID, 0);
				STAT_ADDITION(NumResetClientConnection, 1);
				return;
			}
		}

		// Pre-check passed: defer the actual resend to avoid immediate burst processing.
		// If a pending entry already exists for this player, keep the smaller (earlier) MissingID.
		const FServerBroadcastClientsData& BroadcastClients =
			FServerBroadcastClientsData::Get();
		const uint64 EndpointGeneration =
			BroadcastClients.GetEndpointGeneration(OutUniquePlayerId);
		const uint64 PrimarySessionToken =
			BroadcastClients.GetPrimarySessionToken(OutUniquePlayerId);
		if (!FTsRep::Cache().IsEndpointRouteActive(
			OutUniquePlayerId, EndpointGeneration, PrimarySessionToken))
		{
			return;
		}
		const double ExecuteAt = FPlatformTime::Seconds() + GRawMissingResendDelay;
		FDeferredRawResend& Deferred =
			DeferredRawResendMap.FindOrAdd(OutUniquePlayerId);
		if (Deferred.EndpointGeneration != EndpointGeneration ||
			Deferred.PrimarySessionToken != PrimarySessionToken)
		{
			Deferred = {
				EndpointGeneration, PrimarySessionToken,
				MissingRawDataPacketID, ExecuteAt, Report};
		}
		else if (TsRepPacketSeq::IsNewer(MissingRawDataPacketID, Deferred.MissingRawDataPacketID))
		{
			Deferred.MissingRawDataPacketID = MissingRawDataPacketID;
			Deferred.Cursor = Report;
			Deferred.ExecuteAtTime = ExecuteAt;
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Server] DEFERRED (updated earlier MissingID): Player=%llu MissingID=%d ExecuteIn=%.2fs"),
				OutUniquePlayerId, MissingRawDataPacketID, GRawMissingResendDelay);
		}
		else
		{
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Reliability][Server] DEFERRED (kept existing MissingID=%d, new=%d is not earlier): Player=%llu"),
				Deferred.MissingRawDataPacketID, MissingRawDataPacketID, OutUniquePlayerId);
		}
	}
}

// Server Side.
void FTsRepRunnable::HandleDividedPacketIDMissing(FTsRepReader& TsRepReader, PLAYER_UNIQUE_TYPE OutUniquePlayerId)
{
	// [ReliabilityCostProfile] Divided-missing reports are far rarer than raw ones (observed 7 vs 465
	// in a heavy window), so this is expected to be near-zero cost -- measured anyway so the summary can
	// prove it rather than assume it.
	FRelCostScope RelScope_DividedMissing(&RelCostDividedMissingThisTickMs, GReliabilityCostProfileEnable != 0);

	uint16 MissingDividedPacketID;
	TsRepReader << MissingDividedPacketID;

	UE_LOG(LogTsRepThread, Warning,
		TEXT("[Reliability][Server][Divided] Received Msg_DividedPacketIDMissing from Player=%llu: MissingID=%d ServerCurrentDividedID=%d"),
		OutUniquePlayerId, MissingDividedPacketID, FTsRep::Instance().GetPlayerDividedPacketId(OutUniquePlayerId));
	if (IsTriggerEnabled(ERepFun_Connections))
	{
		STAT_ADDITION(NumDividedMissingReportsReceived, 1);
		// Get or create the inner map for this player (single hash lookup)
		TMap<uint16, double>& PlayerPacketCache = CachedPlayerMissingDividedPackets.FindOrAdd(OutUniquePlayerId);

		const double PruneTime = FPlatformTime::Seconds();
		for (auto It = PlayerPacketCache.CreateIterator(); It; ++It)
		{
			if (PruneTime - It.Value() >= GMissingDividedPacketThrottleTime) It.RemoveCurrent();
		}

		// Check if we should throttle this request
		if (double* LastRequestTime = PlayerPacketCache.Find(MissingDividedPacketID))
		{
			const double CurrentTime = FPlatformTime::Seconds();
			double ElapsedSinceLastRequest = CurrentTime - *LastRequestTime;
			if (ElapsedSinceLastRequest < GMissingDividedPacketThrottleTime)
			{
				UE_LOG(LogTsRepThread, Warning,
					TEXT("[Reliability][Server][Divided] THROTTLED: DividedPacketID=%d for Player=%llu (elapsed=%.2fs < throttle=%.2fs, remaining=%.2fs)"),
					MissingDividedPacketID, OutUniquePlayerId,
					ElapsedSinceLastRequest, GMissingDividedPacketThrottleTime,
					GMissingDividedPacketThrottleTime - ElapsedSinceLastRequest);
				// Prevent Frequent Resend Requests.
				return;
			}
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Reliability][Server][Divided] Throttle elapsed (%.2fs >= %.2fs) for DividedPacketID=%d Player=%llu - proceeding with resend"),
				ElapsedSinceLastRequest, GMissingDividedPacketThrottleTime, MissingDividedPacketID, OutUniquePlayerId);
			// Update the timestamp for this packet
			*LastRequestTime = CurrentTime;
		}
		else
		{
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Reliability][Server][Divided] First request for DividedPacketID=%d from Player=%llu - adding to throttle cache"),
				MissingDividedPacketID, OutUniquePlayerId);
			// First request for this packet ID, add it with current time
			PlayerPacketCache.Add(MissingDividedPacketID, FPlatformTime::Seconds());
		}

// Delayed resend: queue the work instead of running it now; ServerTickSendingData runs
// it when due. If the player already has work queued, keep the smaller MissingID first.
		const FServerBroadcastClientsData& BroadcastClients =
			FServerBroadcastClientsData::Get();
		const uint64 EndpointGeneration =
			BroadcastClients.GetEndpointGeneration(OutUniquePlayerId);
		const uint64 PrimarySessionToken =
			BroadcastClients.GetPrimarySessionToken(OutUniquePlayerId);
		if (!FTsRep::Cache().IsEndpointRouteActive(
			OutUniquePlayerId, EndpointGeneration, PrimarySessionToken))
		{
			return;
		}
		const double ExecuteAt = FPlatformTime::Seconds() + GDividedMissingResendDelay;
		FDeferredDividedResend& Deferred =
			DeferredDividedResendMap.FindOrAdd(OutUniquePlayerId);
		if (Deferred.EndpointGeneration != EndpointGeneration ||
			Deferred.PrimarySessionToken != PrimarySessionToken)
		{
			Deferred = {
				EndpointGeneration, PrimarySessionToken,
				MissingDividedPacketID, ExecuteAt};
		}
		else if (TsRepPacketSeq::IsNewer(MissingDividedPacketID, Deferred.MissingDividedPacketID))
		{
			Deferred.MissingDividedPacketID = MissingDividedPacketID;
			Deferred.Cursor = {};
			Deferred.ExecuteAtTime = ExecuteAt;
			UE_LOG(LogTsRepThread, Warning,
				TEXT("[Reliability][Server][Divided] DEFERRED (updated earlier MissingID): Player=%llu MissingID=%d ExecuteIn=%.2fs"),
				OutUniquePlayerId, MissingDividedPacketID, GDividedMissingResendDelay);
		}
		else
		{
			UE_LOG(LogTsRepThread, Log,
				TEXT("[Reliability][Server][Divided] DEFERRED (kept existing MissingID=%d, new=%d is not earlier): Player=%llu"),
				Deferred.MissingDividedPacketID, MissingDividedPacketID, OutUniquePlayerId);
		}
	}
}

// Server Side.
void FTsRepRunnable::HandleDividedPacketIDAcked(FTsRepReader& TsRepReader, const PLAYER_UNIQUE_TYPE OutUniquePlayerId)
{
	// [ReliabilityCostProfile] Divided ACKs arrive at much higher volume than divided missing-reports
	// (observed 2786 vs 7), so this one is worth measuring even though each call is just a cache erase.
	FRelCostScope RelScope_Ack(&RelCostAckThisTickMs, GReliabilityCostProfileEnable != 0);

	uint16 AckedDividedPacketID;
	TsRepReader << AckedDividedPacketID;
	if (IsTriggerEnabled(ERepFun_Connections))
	{
		STAT_ADDITION(NumDividedAckedReceived, 1);
		FServerBroadcastClientsData::Get().ClearCachedDividedPacketData(OutUniquePlayerId, AckedDividedPacketID);
	}
}

// Server Side.
// Reads the Msg_ClientReliabilityReport payload and folds it into the global aggregate fields on
// FTsRepNetProfileInfo. Three wire groups (see FTsRepClientReliabilityReport): 6 core uint64
// deltas, 4 optional obj-data uint64s, and an optional uint8 real-time loss gauge. The client
// sends deltas-since-last-report for the cumulative fields (not absolute values), so blind
// STAT_ADDITION is correct for those — no per-player bookkeeping needed. The two gauges
// (ObjMaxWaitMs, RealTimeLossPercent) are absolute high-water marks instead, and are aggregated
// with max-across-clients via STAT_SET_VALUE.
//
// This is TELEMETRY ONLY: nothing here feeds resend, ack, liveness, or kick decisions.
//
// The SEND side is compiled out of Shipping clients (see FTsRepRunnable::Tick in TsRepThread.cpp,
// the GClientReliabilityReportIntervalSeconds block) — retail clients no longer pay for the uplink.
// This reader stays compiled in EVERY configuration on purpose: a Shipping DS must still aggregate
// reports from dev/test/DebugGame clients, which is exactly the case the dashboard is used for.
// It also means the type-33 branch keeps consuming its payload rather than falling through to the
// unknown-message path.
void FTsRepRunnable::HandleClientReliabilityReport(FTsRepReader& TsRepReader, const PLAYER_UNIQUE_TYPE OutUniquePlayerId)
{
	// [ReliabilityCostProfile] Telemetry aggregation only (deserialize + STAT_ADDITION). Measured so the
	// summary can distinguish "reliability is expensive" from "reliability *reporting* is expensive" --
	// the latter would be a much easier fix than a thread move.
	FRelCostScope RelScope_ClientReport(&RelCostClientReportThisTickMs, GReliabilityCostProfileEnable != 0);

	// Deserialization lives in TsRepWireCompat so it can be unit-tested without a socket. The two
	// later field groups are OPTIONAL on the wire: "append-only" only makes a format safe for
	// readers that treat appended fields as optional. A client binary predating an append sends a
	// SHORT report; reading its missing tail would trip the FTsRepReader out-of-bounds ensure —
	// a ~1.8s StackWalkAndDump on this receive thread that also marks the reader exhausted,
	// discarding even the fields that WERE present.
	const FTsRepClientReliabilityReport Report = TsRepWireCompat::ReadClientReliabilityReport(TsRepReader);
	if (!Report.bValid)
	{
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Reliability][Server] Truncated reliability report from Player=%llu: too short for the %llu core delta bytes — discarding."),
			OutUniquePlayerId, (uint64)TsRepWireCompat::ReliabilityReportCoreBytes);
		return;
	}
	const uint64 GapDelta            = Report.GapDelta;
	const uint64 LargeGapDelta       = Report.LargeGapDelta;
	const uint64 OutOfOrderDelta     = Report.OutOfOrderDelta;
	const uint64 DeadlockDelta       = Report.DeadlockDelta;
	const uint64 ExpectedDelta       = Report.ExpectedDelta;
	const uint64 MissingDelta        = Report.MissingDelta;
	const uint64 ObjResolvedDelta    = Report.ObjResolvedDelta;
	const uint64 ObjStaleDelta       = Report.ObjStaleDelta;
	const uint64 ObjUnresolvedDelta  = Report.ObjUnresolvedDelta;
	const uint64 ObjMaxWaitMs        = Report.ObjMaxWaitMs;
	const uint8  RealTimeLossPercent = Report.RealTimeLossPercent;

	// A short report means the sender's binary is older than this DS's. Surface it once per DS
	// lifetime at Warning: the aggregate telemetry is silently incomplete while such clients are
	// connected, and a version-skewed client is worth knowing about on its own.
	if (Report.IsLegacySender() && !bLegacyClientReliabilityReportLogged)
	{
		bLegacyClientReliabilityReportLogged = true;
		FString Ip;
		uint16 Port;
		FTsRepUtils::GetIPAndPortFromUniqueNumber(OutUniquePlayerId, Ip, Port);
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Reliability][Server] Player=%llu (%s:%u) sent a SHORT reliability report (obj-data fields %s, loss gauge %s) — ")
			TEXT("that client binary predates this DS's wire layout. Core deltas are still credited; the missing ")
			TEXT("fields read as 0. Logged once per DS lifetime."),
			OutUniquePlayerId, *Ip, Port,
			Report.bHasObjDataFields ? TEXT("present") : TEXT("MISSING"),
			Report.bHasLossGauge ? TEXT("present") : TEXT("MISSING"));
	}

	UE_LOG(LogTsRepThread, Verbose,
		TEXT("[Reliability][Server] Client report from Player=%llu: Gap=%llu LargeGap=%llu OOO=%llu Deadlock=%llu Expected=%llu Missing=%llu | ObjData resolved-after-wait=%llu gaveUpStale=%llu gaveUpUnresolved=%llu maxWaitMs=%llu | RealTimeLoss=%u%%"),
		OutUniquePlayerId, GapDelta, LargeGapDelta, OutOfOrderDelta, DeadlockDelta, ExpectedDelta, MissingDelta,
		ObjResolvedDelta, ObjStaleDelta, ObjUnresolvedDelta, ObjMaxWaitMs, RealTimeLossPercent);

// Any deadlock-prevention report is a high-priority alert: the client had to force the
// cache forward because the server resend did not arrive.
	if (DeadlockDelta > 0)
	{
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[Reliability][Server] *** Client Player=%llu reported DeadlockPrevention triggers x%llu — investigate resend latency"),
			OutUniquePlayerId, DeadlockDelta);
	}

	// Obj-data unresolved give-ups = real property data lost; surface as a warning for live-ops.
	if (ObjUnresolvedDelta > 0)
	{
		UE_LOG(LogTsRepThread, Warning,
			TEXT("[ObjSpecificData][Server] *** Client Player=%llu reported %llu obj-data retries that gave up UNRESOLVED (real data loss) — investigate spawn/relevancy"),
			OutUniquePlayerId, ObjUnresolvedDelta);
	}

	if (GapDelta > 0)        STAT_ADDITION(ClientReportedGapEvents,            GapDelta);
	if (LargeGapDelta > 0)   STAT_ADDITION(ClientReportedLargeGapEvents,       LargeGapDelta);
	if (OutOfOrderDelta > 0) STAT_ADDITION(ClientReportedOutOfOrderReceives,   OutOfOrderDelta);
	if (DeadlockDelta > 0)   STAT_ADDITION(ClientReportedDeadlockEvents,       DeadlockDelta);
	if (ExpectedDelta > 0)   STAT_ADDITION(ClientReportedExpectedPackets,      ExpectedDelta);
	if (MissingDelta > 0)    STAT_ADDITION(ClientReportedMissingPackets,       MissingDelta);
	if (ObjResolvedDelta > 0)   STAT_ADDITION(ClientReportedObjDataResolvedAfterWait,  ObjResolvedDelta);
	if (ObjStaleDelta > 0)      STAT_ADDITION(ClientReportedObjDataGaveUpStale,        ObjStaleDelta);
	if (ObjUnresolvedDelta > 0) STAT_ADDITION(ClientReportedObjDataGaveUpUnresolved,   ObjUnresolvedDelta);
	// Max-wait is a high-water-mark aggregated across clients: keep the max, not the sum.
	if (ObjMaxWaitMs > NetProfileInfo.ClientReportedObjDataMaxResolveWaitMs)
	{
		STAT_SET_VALUE(ClientReportedObjDataMaxResolveWaitMs, ObjMaxWaitMs);
	}
	// Real-time loss gauge: keep the max (worst client) so the dashboard surfaces the most
	// degraded connection. STAT_SET_VALUE sets (not adds), mirroring the Max-wait pattern above.
	if (RealTimeLossPercent > NetProfileInfo.ClientRealTimeLossPercentMax)
	{
		STAT_SET_VALUE(ClientRealTimeLossPercentMax, RealTimeLossPercent);
	}
}

// Profile thread. Emits one Log-level summary line every GReliabilitySummaryLogIntervalSeconds.
// Intended call site: right after ServerTickStatData() in Run(), so NetProfileInfo is freshly
// rolled up. NetProfileInfo is owned by the Profile-thread runnable and only mutated there
// (via the reflection drain), so direct reads here are race-free.
void FTsRepRunnable::TickReliabilitySummaryLog()
{
	if (GReliabilitySummaryLogIntervalSeconds <= 0.0f) return;

	const double Now = FPlatformTime::Seconds();

	// First call: just stamp the time and skip — we want at least one full interval of
	// accumulation before the first line, otherwise the first summary is all zeros and
	// would just be noise on process start.
	if (LastReliabilitySummaryLogTime <= 0.0)
	{
		LastReliabilitySummaryLogTime = Now;
		return;
	}
	if ((Now - LastReliabilitySummaryLogTime) < static_cast<double>(GReliabilitySummaryLogIntervalSeconds))
	{
		return;
	}
	LastReliabilitySummaryLogTime = Now;

	const FTsRepNetProfileInfo& S = NetProfileInfo;
	// Client-detected raw missing rate (denominator = expected packet slots).
	const double ClientMissingRatePercent = (S.ClientReportedExpectedPackets > 0)
		? (static_cast<double>(S.ClientReportedMissingPackets) / static_cast<double>(S.ClientReportedExpectedPackets) * 100.0)
		: 0.0;
	UE_LOG(LogTsRepThread, Log,
		TEXT("[Reliability][Summary] "
		     "ServerReports rcv=%llu ign=%llu | DivReports rcv=%llu ack=%llu | "
		     "Resent raw=%llu div=%llu | FetchFail raw=%llu div=%llu | DivRetryLimitDropped=%llu | "
		     "AggResend=%u%% MaxAge=%ums PeakRetry=%u | DeferredQ raw=%d div=%d | Resets=%llu | "
		     "ClientUplink Gap=%llu LargeGap=%llu OOO=%llu Deadlock=%llu | "
		     "ClientRealTimeLoss=%u%% (worst client, sliding window) | "
		     "ClientMissRateCumulative=%.3f%% (miss=%llu/exp=%llu, session avg, reorder-polluted)"),
		S.NumMissingReportsReceived, S.NumMissingReportsIgnored,
		S.NumDividedMissingReportsReceived, S.NumDividedAckedReceived,
		S.NumPendingResentRawData, S.NumPendingResentDividedPacketData,
		S.NumResendFetchFailed, S.NumDividedResendFetchFailed,
		S.NumDividedResendRetryLimitDropped,
		static_cast<uint32>(S.AggregateResendRatioPercent), S.MaxDeferredRawResendAgeMs, S.MaxResendRetryCountSeen,
		S.NumDeferredRawResend, S.NumDeferredDividedResend, S.NumResetClientConnection,
		S.ClientReportedGapEvents, S.ClientReportedLargeGapEvents,
		S.ClientReportedOutOfOrderReceives, S.ClientReportedDeadlockEvents,
		S.ClientRealTimeLossPercentMax,
		ClientMissingRatePercent, S.ClientReportedMissingPackets, S.ClientReportedExpectedPackets);

	// Per-drain fairness-cap validation (tsrep.RawResendPerDrainCap / DividedResendPerDrainCap /
	// MissingReportPreCheckCap). Non-zero Caps = the cap engaged and bounded a heavy-loss player's
	// would-be burst this interval; ReDeferred = packet volume carried to later drains. Validation:
	// Cap rate rising during a heavy-loss player's session, correlated with reduced Resets and
	// stable ClientUplink Gap/Deadlock for the OTHER players => the stall is being prevented.
	UE_LOG(LogTsRepThread, Log,
		TEXT("[Reliability][Summary][Fairness] "
		     "RawCaps=%llu RawReDeferred=%llu | DivCaps=%llu DivReDeferred=%llu | PreCheckCapped=%llu"),
		S.NumRawResendFairnessCaps, S.NumRawResendReDeferred,
		S.NumDividedResendFairnessCaps, S.NumDividedResendReDeferred,
		S.NumMissingReportPreCheckCapped);

	// Seamless-travel obj-data hygiene summary. ResolvedAfterWait = data SAVED by the load-aware
	// retry; GaveUpUnresolved = real data loss (should stay ~0). StreamResets = travel purges fired.
	UE_LOG(LogTsRepThread, Log,
		TEXT("[ObjSpecificData][Summary] "
		     "StreamResetsOnTravel=%llu PacketsPurged=%llu | "
		     "ResolvedAfterWait=%llu GaveUpStale=%llu GaveUpUnresolved=%llu MaxResolveWaitMs=%llu"),
		S.NumObjDataStreamResetOnTravel, S.NumObjDataStreamResetPacketsPurged,
		S.ClientReportedObjDataResolvedAfterWait, S.ClientReportedObjDataGaveUpStale,
		S.ClientReportedObjDataGaveUpUnresolved, S.ClientReportedObjDataMaxResolveWaitMs);
}

// [ReliabilityCostProfile] Called once per tick from Run(), on EVERY rep thread, with that thread's total
// tick wall time. Rolls the per-tick reliability cost buckets into cumulative totals + high-water-marks,
// emits a throttled summary, then clears the buckets.
//
// Purpose: decide, with numbers instead of intuition, whether the reliability/resend path deserves its
// own thread. The path runs on Main today (ERepFun_Connections is a child of ERepFun_Main and no
// Connections thread exists) and had no instrumentation, while the existing PerConnCostProfile covers
// only Variables/RPCs. Reading the output:
//   - relTotal/tick vs tickTotal  -> reliability's SHARE of the owning thread. A dedicated thread can
//     only ever recover this share; if it is a few percent, a thread move is not the lever.
//   - peak/tick vs tickPeriod     -> whether a single bad tick can blow the tick budget (the real
//     latency risk, invisible in averages).
//   - per-op microseconds         -> whether cost is volume (many cheap ops -> reduce amplification)
//     or unit cost (few expensive ops -> optimize the op).
// Thread-affinity note: every field touched here is a plain member of this runnable, written only by its
// own thread, so no synchronization is required.
void FTsRepRunnable::TickReliabilityCostProfile(double InTickCostMs, double InTickPeriodMs)
{
	if (GReliabilityCostProfileEnable == 0)
	{
		// Profiling off: clear everything so toggling the CVar back on starts a fresh measurement window
		// rather than resuming against stale peaks/averages.
		if (RelCostTotalMs != 0.0 || ThreadTickCostTotalMs != 0.0)
		{
			RelCostMissingReportThisTickMs = RelCostPreCheckThisTickMs = 0.0;
			RelCostRawDrainThisTickMs = RelCostDividedDrainThisTickMs = 0.0;
			RelCostDividedMissingThisTickMs = RelCostAckThisTickMs = RelCostClientReportThisTickMs = 0.0;
			RelOpsMissingReportThisTick = RelOpsPreCheckFetchThisTick = 0;
			RelOpsRawResendThisTick = RelOpsDividedResendThisTick = 0;
			RelCostTotalMs = RelCostMissingReportTotalMs = RelCostPreCheckTotalMs = 0.0;
			RelCostRawDrainTotalMs = RelCostDividedDrainTotalMs = RelCostOtherTotalMs = 0.0;
			RelOpsMissingReportTotal = RelOpsPreCheckFetchTotal = 0;
			RelOpsRawResendTotal = RelOpsDividedResendTotal = 0;
			RelCostPerTickPeakMs = RelCostMissingReportPerTickPeakMs = RelCostRawDrainPerTickPeakMs = 0.0;
			ThreadTickCostThisTickMs = ThreadTickCostTotalMs = ThreadTickCostPeakMs = 0.0;
			ThreadTickCountProfiled = 0;
		}
		return;
	}

	// "Other" groups the cheap handlers so the summary stays one line; they are broken out only if they
	// ever grow enough to matter.
	const double OtherThisTickMs = RelCostDividedMissingThisTickMs + RelCostAckThisTickMs + RelCostClientReportThisTickMs;
	// NOTE: PreCheck is NOT added here -- it is nested inside the missing-report handler's scope and would
	// be double-counted. It is reported as a breakdown of that handler instead.
	const double RelThisTickMs = RelCostMissingReportThisTickMs + RelCostRawDrainThisTickMs
		+ RelCostDividedDrainThisTickMs + OtherThisTickMs;

	// Cumulative rollup.
	RelCostTotalMs               += RelThisTickMs;
	RelCostMissingReportTotalMs  += RelCostMissingReportThisTickMs;
	RelCostPreCheckTotalMs       += RelCostPreCheckThisTickMs;
	RelCostRawDrainTotalMs       += RelCostRawDrainThisTickMs;
	RelCostDividedDrainTotalMs   += RelCostDividedDrainThisTickMs;
	RelCostOtherTotalMs          += OtherThisTickMs;
	RelOpsMissingReportTotal     += RelOpsMissingReportThisTick;
	RelOpsPreCheckFetchTotal     += RelOpsPreCheckFetchThisTick;
	RelOpsRawResendTotal         += RelOpsRawResendThisTick;
	RelOpsDividedResendTotal     += RelOpsDividedResendThisTick;

	// Per-tick high-water-marks. Unfiltered on purpose: unlike the per-connection profiler (which rejects
	// outliers above tsrep.TimeBudgetProfile.OutlierMs so one stall cannot poison a budget SUGGESTION),
	// this peak exists precisely to catch the worst tick. A rare 20ms reliability tick is the strongest
	// argument for offloading, so it must not be filtered away.
	RelCostPerTickPeakMs             = FMath::Max(RelCostPerTickPeakMs, RelThisTickMs);
	RelCostMissingReportPerTickPeakMs = FMath::Max(RelCostMissingReportPerTickPeakMs, RelCostMissingReportThisTickMs);
	RelCostRawDrainPerTickPeakMs      = FMath::Max(RelCostRawDrainPerTickPeakMs, RelCostRawDrainThisTickMs);

	// Thread total tick cost (the denominator).
	ThreadTickCostThisTickMs = InTickCostMs;
	ThreadTickCostTotalMs   += InTickCostMs;
	ThreadTickCostPeakMs     = FMath::Max(ThreadTickCostPeakMs, InTickCostMs);
	++ThreadTickCountProfiled;

	// Throttled summary. Emitted at Log level (not gated on GIsTsRepThreadStatEnabled) so a load test only
	// needs the one CVar. Threads that never touch reliability (Variables / RPCs / ObjPlayer tiers) would
	// otherwise print an all-zero reliability line every second, so for those we only report the tick-cost
	// half -- that is still the useful new signal (per-thread cost visibility beyond Variables/RPCs).
	const double NowSeconds = FPlatformTime::Seconds();
	if (GReliabilityCostProfileLogIntervalSeconds > 0.0f
		&& (NowSeconds - LastReliabilityCostProfileLogSeconds) >= static_cast<double>(GReliabilityCostProfileLogIntervalSeconds))
	{
		LastReliabilityCostProfileLogSeconds = NowSeconds;

		const double SafeTicks    = static_cast<double>(FMath::Max<int64>(ThreadTickCountProfiled, 1));
		const double AvgTickMs    = ThreadTickCostTotalMs / SafeTicks;
		const double AvgRelMs     = RelCostTotalMs / SafeTicks;
		// Share of this thread's total CPU time spent in reliability. This is the ceiling on what moving
		// the path to another thread could give back to this one.
		const double RelSharePct  = (ThreadTickCostTotalMs > 0.0) ? (RelCostTotalMs / ThreadTickCostTotalMs * 100.0) : 0.0;
		// Per-operation cost in microseconds: separates "many cheap ops" (fix amplification) from
		// "few expensive ops" (fix the op).
		const double UsPerReport  = (RelOpsMissingReportTotal > 0) ? (RelCostMissingReportTotalMs * 1000.0 / RelOpsMissingReportTotal) : 0.0;
		const double UsPerFetch   = (RelOpsPreCheckFetchTotal > 0) ? (RelCostPreCheckTotalMs * 1000.0 / RelOpsPreCheckFetchTotal) : 0.0;
		const double UsPerRawSend = (RelOpsRawResendTotal > 0)     ? (RelCostRawDrainTotalMs * 1000.0 / RelOpsRawResendTotal) : 0.0;
		const double UsPerDivSend = (RelOpsDividedResendTotal > 0) ? (RelCostDividedDrainTotalMs * 1000.0 / RelOpsDividedResendTotal) : 0.0;

		const bool bOwnsReliability = IsTriggerEnabled(ERepFun_Connections);
		if (bOwnsReliability || RelCostTotalMs > 0.0)
		{
			UE_LOG(LogTsRepThread, Log,
				TEXT("%s [ReliabilityCostProfile] tick(ms): avg=%.3f peak=%.3f n=%lld | "
				     "rel(ms): avg=%.3f peak=%.3f share=%.1f%% | "
				     "sites avg(ms): missingReport=%.3f (preCheck=%.3f nested) rawDrain=%.3f divDrain=%.3f other=%.3f | "
				     "peaks(ms): missingReport=%.3f rawDrain=%.3f | "
				     "ops: reports=%lld preCheckFetch=%lld rawResend=%lld divResend=%lld | "
				     "us/op: report=%.1f fetch=%.2f rawSend=%.1f divSend=%.1f"),
				*ThreadName,
				AvgTickMs, ThreadTickCostPeakMs, ThreadTickCountProfiled,
				AvgRelMs, RelCostPerTickPeakMs, RelSharePct,
				RelCostMissingReportTotalMs / SafeTicks, RelCostPreCheckTotalMs / SafeTicks,
				RelCostRawDrainTotalMs / SafeTicks, RelCostDividedDrainTotalMs / SafeTicks,
				RelCostOtherTotalMs / SafeTicks,
				RelCostMissingReportPerTickPeakMs, RelCostRawDrainPerTickPeakMs,
				RelOpsMissingReportTotal, RelOpsPreCheckFetchTotal, RelOpsRawResendTotal, RelOpsDividedResendTotal,
				UsPerReport, UsPerFetch, UsPerRawSend, UsPerDivSend);

			// Verdict hint so the decision does not require re-deriving the arithmetic from the numbers
			// above. This is a triage signal, not a policy.
			//
			// The worst-tick half of the test is RELATIVE to the tick period, not a fixed millisecond
			// count. First live measurement (74 players, real loss): share=1.2%, worstTick=6.3ms against a
			// 33.3ms period -- i.e. 27ms of headroom left, yet a fixed 5ms threshold fired the Warning on
			// every single summary (167 lines). A spike only matters if it threatens the tick budget, so
			// the bar is half the period. Both halves must be genuinely alarming: reliability at a low
			// single-digit share cannot be fixed by moving it to another thread, because the share IS the
			// ceiling on what the move could recover.
			const double WorstTickBudgetPct = (InTickPeriodMs > 0.0) ? (RelCostPerTickPeakMs / InTickPeriodMs * 100.0) : 0.0;
			if (RelSharePct >= 15.0 || WorstTickBudgetPct >= 50.0)
			{
				UE_LOG(LogTsRepThread, Warning,
					TEXT("%s [ReliabilityCostProfile] *** Reliability is a material load on this thread "
					     "(share=%.1f%%, worstTick=%.3fms = %.0f%% of the %.1fms tick period). A dedicated "
					     "reliability thread is worth costing out; note it requires moving CachedRawData "
					     "ownership (FServerBroadcastClientsData is a per-thread TThreadSingleton) -- a "
					     "separate thread reading its own empty copy would silently break all resends."),
					*ThreadName, RelSharePct, RelCostPerTickPeakMs, WorstTickBudgetPct, InTickPeriodMs);
			}
		}
		else
		{
			// Thread does not own reliability: report cost visibility only.
			UE_LOG(LogTsRepThread, Log,
				TEXT("%s [ReliabilityCostProfile] tick(ms): avg=%.3f peak=%.3f n=%lld | rel: none (thread does not own ERepFun_Connections)"),
				*ThreadName, AvgTickMs, ThreadTickCostPeakMs, ThreadTickCountProfiled);
		}
	}

	// Clear per-tick buckets for the next tick.
	RelCostMissingReportThisTickMs = RelCostPreCheckThisTickMs = 0.0;
	RelCostRawDrainThisTickMs = RelCostDividedDrainThisTickMs = 0.0;
	RelCostDividedMissingThisTickMs = RelCostAckThisTickMs = RelCostClientReportThisTickMs = 0.0;
	RelOpsMissingReportThisTick = RelOpsPreCheckFetchThisTick = 0;
	RelOpsRawResendThisTick = RelOpsDividedResendThisTick = 0;
}
