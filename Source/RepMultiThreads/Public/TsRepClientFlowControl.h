// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

// Shared serial arithmetic for raw and divided IDs. 0 and 65535 are reserved.
namespace TsRepPacketSeq
{
	static constexpr uint32_t Period = 65534;
	inline bool IsValid(uint16_t Id) { return Id >= 1 && Id <= Period; }
	inline uint16_t Next(uint16_t Id) { return Id >= Period ? 1 : uint16_t(Id + 1); }
	inline uint32_t Forward(uint16_t A, uint16_t B) { return (uint32_t(B) + Period - uint32_t(A)) % Period; }
	inline int32_t Diff(uint16_t A, uint16_t B)
	{
		const uint32_t F = Forward(A, B);
		return F > Period / 2 ? int32_t(F) - int32_t(Period) : int32_t(F);
	}
	inline bool IsNewer(uint16_t A, uint16_t B) { return Diff(A, B) > 0; }
}

// Engine-independent policies so the actual production budget and queue can be stress-tested
// with a deterministic clock. All sizes are bytes; time is monotonic wall-clock seconds.
namespace TsRepClientFlowControl
{
    constexpr uint8_t RecoveryPriorityFlag = 0x80;
    inline bool IsRecovery(uint8_t Priority) { return (Priority & RecoveryPriorityFlag) != 0; }
    inline uint8_t BasePriority(uint8_t Priority) { return Priority & ~RecoveryPriorityFlag; }
    inline uint8_t RecoveryPriority(uint8_t Priority) { return Priority | RecoveryPriorityFlag; }

    // IDs 0 and 65535 are reserved. Count a missing range without expanding an attacker-
    // supplied interval; a caller materializes only the prefix its work allowance can process.
    inline uint32_t MissingPacketCount(uint16_t Current, uint16_t Start)
    {
        if (!TsRepPacketSeq::IsValid(Current) || !TsRepPacketSeq::IsValid(Start)) return 0;
        const int32_t Distance = TsRepPacketSeq::Diff(Start, Current);
        return Distance >= 0 ? uint32_t(Distance) + 1 : 0;
    }
    inline uint16_t MissingPacketAt(uint16_t Start, uint32_t Offset)
    {
        return static_cast<uint16_t>((uint32_t{Start} - 1 + Offset) % TsRepPacketSeq::Period + 1);
    }

    inline bool ShouldKickForRawGap(bool Enabled, uint32_t MissingCount, int32_t Threshold)
    {
        return Enabled && MissingCount >= static_cast<uint32_t>(std::max(1, Threshold));
    }

    // 首个缺包序号前移或缺包数量减少，均说明客户端正在恢复。
    // 有效序号为 1..65534，使用序列号运算处理 65534 -> 1 的回绕。
    // 无效、相同或方向不明的序号不代表进展，但缺包数量减少仍可作为恢复证据。
    inline bool IsRawGapRecoveryProgress(uint16_t PreviousMissingID, uint32_t PreviousMissingCount,
        uint16_t MissingID, uint32_t MissingCount)
    {
        constexpr uint32_t PacketIDModulus = 65534u;
        constexpr uint32_t PacketIDHalfRange = PacketIDModulus / 2u;
        const bool bValidPrevious = PreviousMissingID > 0 && PreviousMissingID < 65535;
        const bool bValidCurrent = MissingID > 0 && MissingID < 65535;
        const bool bCountShrank = MissingCount < PreviousMissingCount;
        if (!bValidPrevious || !bValidCurrent)
        {
            return bCountShrank;
        }

        const uint32_t ForwardDistance =
            (static_cast<uint32_t>(MissingID) + PacketIDModulus - PreviousMissingID) % PacketIDModulus;
        const bool bMissingIDAdvanced = ForwardDistance > 0 && ForwardDistance < PacketIDHalfRange;
        return bCountShrank || bMissingIDAdvanced;
    }

    struct FRawGapObservation
    {
        uint64_t PrimarySessionToken = 0;
        uint32_t ConsecutiveReports = 0;
        double LastReportSeconds = 0.0;
        uint16_t LastMissingPacketID = 0;
        uint32_t LastMissingPacketCount = 0;
    };

    struct FRawGapObservationResult
    {
        bool bRecoveryProgress = false;
        bool bImmediateKick = false;
        bool bRepeatedNoProgress = false;
    };

    // 更新单个会话在观察窗口内的大缺包状态；调用方负责验证路由和会话。
    // 将时间、恢复进展和阈值策略独立出来，以便在无网络驱动时进行确定性测试。
    inline FRawGapObservationResult ObserveRawGap(
        FRawGapObservation& Observation,
        uint64_t PrimarySessionToken,
        uint16_t MissingPacketID,
        uint32_t MissingPacketCount,
        double NowSeconds,
        double ObservationWindowSeconds,
        int32_t RequiredReports,
        int32_t ImmediateKickThreshold)
    {
        FRawGapObservationResult Result;
        Result.bImmediateKick = ImmediateKickThreshold > 0 &&
            MissingPacketCount >= static_cast<uint32_t>(ImmediateKickThreshold);

        const double EffectiveWindow = std::max(0.1, ObservationWindowSeconds);
        const bool bNewSession = Observation.PrimarySessionToken != PrimarySessionToken;
        const bool bObservationExpired = Observation.LastReportSeconds > 0.0 &&
            NowSeconds - Observation.LastReportSeconds > EffectiveWindow;
        if (bNewSession || bObservationExpired)
        {
            Observation = {};
            Observation.PrimarySessionToken = PrimarySessionToken;
        }

        if (Observation.ConsecutiveReports > 0)
        {
            Result.bRecoveryProgress = IsRawGapRecoveryProgress(
                Observation.LastMissingPacketID,
                Observation.LastMissingPacketCount,
                MissingPacketID,
                MissingPacketCount);
        }

        Observation.ConsecutiveReports = Result.bRecoveryProgress
            ? 1u
            : Observation.ConsecutiveReports + 1u;
        Observation.LastReportSeconds = NowSeconds;
        Observation.LastMissingPacketID = MissingPacketID;
        Observation.LastMissingPacketCount = MissingPacketCount;
        Result.bRepeatedNoProgress = Observation.ConsecutiveReports >=
            static_cast<uint32_t>(std::max(1, RequiredReports));
        return Result;
    }

    inline bool IsKickSessionCurrent(uint64_t ExpectedToken, uint64_t ActualToken)
    {
        return ExpectedToken != 0 && ExpectedToken == ActualToken;
    }

    // Each due entry needs one examination and at least one lookup. Divided recovery gets
    // half the tick budget, so four is the smallest total that can make progress in both paths.
    inline int32_t RecoveryDrainWork(int32_t Requested) { return std::max(4, Requested); }

    inline bool TryBeginRecoveryEntry(int32_t& Remaining, int32_t* DividedRemaining = nullptr)
    {
        // Leave the entry queued if this examination would consume its last lookup slot.
        // Failed admission must not debit either budget or steal work from the raw path.
        if (Remaining < 2 || (DividedRemaining && *DividedRemaining < 2)) return false;
        --Remaining;
        if (DividedRemaining) --*DividedRemaining;
        return true;
    }

    // Freeze the requested end once. Every attempted lookup advances, including cache misses;
    // new packets and repeated reports cannot turn a bounded continuation into a prefix loop.
    struct FRecoveryCursor
    {
        uint16_t End = 0, Next = 0;
        uint32_t Total = 0, Remaining = 0;
        bool Started = false;
        void Begin(uint16_t Current, uint16_t Start)
        {
            if (Started) return;
            Started = true;
            End = Current;
            Next = Start;
            Total = Remaining = MissingPacketCount(Current, Start);
        }
        void Advance()
        {
            if (!Remaining) return;
            --Remaining;
            Next = MissingPacketAt(Next, 1);
        }
    };

    inline bool MustWaitForHandshake(bool Ready, bool HasBacklog)
    {
        return !Ready || HasBacklog;
    }

    // Shared by every replication thread participating in one recording. Saving closes
    // admission under the same lock: in-flight producers cannot create a silent tail hole.
    class FReplayRecordingState
    {
        mutable std::mutex Mutex;
        uint64_t Pending = 0;
        bool Failed = false, Closed = false;
    public:
        bool TryBeginRecord()
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            if (Failed || Closed) return false;
            ++Pending;
            return true;
        }
        void EndRecord(bool Delivered)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            if (!Delivered) Failed = true;
            --Pending;
        }
        bool Fail()
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            const bool FirstFailure = !Failed;
            Failed = true;
            return FirstFailure;
        }
        bool IsRecording() const
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            return !Failed && !Closed;
        }
        bool Finalize()
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            if (Closed) return false;
            Closed = true;
            Failed |= Pending != 0;
            return !Failed;
        }
    };

    // Shared across legacy clones as well as ownership transfers. Discarding the last copy
    // without a successful send fails the recording, including queue shutdown and expiry.
    class FReplayRecord
    {
        bool Delivered = false;
    public:
        const std::shared_ptr<FReplayRecordingState> State;
        explicit FReplayRecord(std::shared_ptr<FReplayRecordingState> InState) : State(std::move(InState)) {}
        ~FReplayRecord() { State->EndRecord(Delivered); }
        void Complete(bool Success) { Delivered = Success; if (!Success) State->Fail(); }
        static std::shared_ptr<FReplayRecord> TryCreate(const std::shared_ptr<FReplayRecordingState>& State)
        {
            if (!State || !State->TryBeginRecord()) return nullptr;
            return std::make_shared<FReplayRecord>(State);
        }
    };

    // UniqueId is assigned once before the add-client command is broadcast to all threads.
    // Weak entries allow completed recordings to be freed, while queued records retain their
    // original state and cannot invalidate or join a replacement recording.
    class FReplayRecordingRegistry
    {
        std::mutex Mutex;
        std::unordered_map<int32_t, std::weak_ptr<FReplayRecordingState>> States;
    public:
        std::shared_ptr<FReplayRecordingState> Acquire(int32_t Id)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            for (auto It = States.begin(); It != States.end();)
                if (It->second.expired()) It = States.erase(It); else ++It;
            auto& Slot = States[Id];
            auto State = Slot.lock();
            if (!State) { State = std::make_shared<FReplayRecordingState>(); Slot = State; }
            return State;
        }
    };

    struct FRateLimits
    {
        double BytesPerSecond = 1024.0 * 1024.0;
        double BurstBytes = 128.0 * 1024.0;
        double RetryBytesPerSecond = 128.0 * 1024.0;
        double RetryBurstBytes = 32.0 * 1024.0;
    };

    class FTokenBucket
    {
        double Tokens = 0;
        double LastTime = 0;
        bool Initialized = false;
    public:
        void Refill(double Now, double Rate, double Burst)
        {
            if (!std::isfinite(Now)) return;
            Rate = std::max(0.0, Rate);
            Burst = std::max(0.0, Burst);
            if (!Initialized)
            {
                Initialized = true;
                LastTime = Now;
                Tokens = Burst;
            }
            else
            {
                Tokens = std::min(Burst, Tokens + std::max(0.0, Now - LastTime) * Rate);
                LastTime = std::max(LastTime, Now);
            }
        }
        bool CanSpend(uint64_t Bytes) const { return Initialized && Tokens >= static_cast<double>(Bytes); }
        void Spend(uint64_t Bytes) { Tokens = std::max(0.0, Tokens - static_cast<double>(Bytes)); }
    };

    struct FSendBudget
    {
        FTokenBucket Total;
        FTokenBucket Retry;
        // Called only immediately before the socket attempt. Failed/partial attempts are charged
        // conservatively too. Priority, retry and recovery cannot mint a second total allowance.
        bool TrySpend(uint64_t Bytes, bool Recovery, double Now, const FRateLimits& Limits)
        {
            Total.Refill(Now, Limits.BytesPerSecond, Limits.BurstBytes);
            Retry.Refill(Now, Limits.RetryBytesPerSecond, Limits.RetryBurstBytes);
            if (!Total.CanSpend(Bytes) || (Recovery && !Retry.CanSpend(Bytes))) return false;
            Total.Spend(Bytes);
            if (Recovery) Retry.Spend(Bytes);
            return true;
        }
    };

    struct FQueueLimits
    {
        uint64_t PeerItems = 1024;
        uint64_t PeerBytes = 512 * 1024;
        uint64_t TotalItems = 65536;
        uint64_t TotalBytes = 64 * 1024 * 1024;
        double MaxAgeSeconds = 5.0;
    };

    inline bool CanAdmit(uint64_t Count, uint64_t Bytes, uint64_t Incoming,
        uint64_t MaxCount, uint64_t MaxBytes)
    {
        return Incoming > 0 && Count < MaxCount && Incoming <= MaxBytes && Bytes <= MaxBytes - Incoming;
    }
    inline bool IsExpired(double Added, double Now, double MaxAge)
    {
        return !std::isfinite(Added) || !std::isfinite(Now) || MaxAge <= 0 || Now - Added >= MaxAge;
    }

    // Multiple producers, one consumer. One item per active peer per round; the factory executes
    // only after admission so rejected traffic never allocates/copies its queued payload.
    template <typename T> class TBoundedFairQueue
    {
        struct FEntry { std::unique_ptr<T> Data; uint64_t Bytes; double Added; };
        // MSVC's deque allocates a block per entry of this size. Store bursts
        // contiguously instead, keeping the number of slots bounded by peak
        // live depth. Consumed slots no longer own a payload.
        struct FPeer
        {
            std::vector<FEntry> Entries;
            size_t Head = 0;
            uint64_t Bytes = 0;
            size_t Count() const { return Entries.size() - Head; }
            void Append(FEntry Entry)
            {
                if (Head && Head >= Count() && Entries.size() == Entries.capacity())
                {
                    Entries.erase(Entries.begin(), Entries.begin() + Head);
                    Head = 0;
                }
                Entries.push_back(std::move(Entry));
            }
        };
        std::mutex Mutex;
        std::unordered_map<uint64_t, FPeer> Peers;
        std::deque<uint64_t> Active;
        uint64_t Items = 0, Bytes = 0;
        bool Closed = false;
    public:
        template <typename Factory>
        bool TryPush(uint64_t Peer, uint64_t Size, double Now, const FQueueLimits& Limits, Factory Make)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            if (Closed || !CanAdmit(Items, Bytes, Size, Limits.TotalItems, Limits.TotalBytes)) return false;
            auto Found = Peers.find(Peer);
            const uint64_t PeerItems = Found == Peers.end() ? 0 : Found->second.Count();
            const uint64_t PeerBytes = Found == Peers.end() ? 0 : Found->second.Bytes;
            if (!CanAdmit(PeerItems, PeerBytes, Size, Limits.PeerItems, Limits.PeerBytes)) return false;
            std::unique_ptr<T> Data(Make());
            if (!Data) return false;
            auto& Queue = Found == Peers.end() ? Peers[Peer] : Found->second;
            if (!Queue.Count()) Active.push_back(Peer);
            Queue.Append({std::move(Data), Size, Now});
            Queue.Bytes += Size;
            ++Items;
            Bytes += Size;
            return true;
        }
        // A producer stages a bounded run for ONE peer on its stack. Test
        // admission for each record before constructing its owning payload.
        // The caller handles a partial admission like any other overflow.
        template <typename SizeAt, typename Factory>
        size_t TryPushBatch(uint64_t Peer, size_t Count, double Now, const FQueueLimits& Limits,
                            SizeAt GetSize, Factory Make)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            if (Closed || !Count) return 0;
            auto Found = Peers.find(Peer);
            FPeer* Queue = Found == Peers.end() ? nullptr : &Found->second;
            size_t Accepted = 0;
            for (; Accepted < Count; ++Accepted)
            {
                const uint64_t Size = GetSize(Accepted);
                if (!CanAdmit(Items, Bytes, Size, Limits.TotalItems, Limits.TotalBytes) ||
                    !CanAdmit(Queue ? Queue->Count() : 0, Queue ? Queue->Bytes : 0,
                              Size, Limits.PeerItems, Limits.PeerBytes)) break;
                std::unique_ptr<T> Data(Make(Accepted));
                if (!Data) break;
                if (!Queue) Queue = &Peers[Peer];
                if (!Queue->Count()) Active.push_back(Peer);
                Queue->Append({std::move(Data), Size, Now});
                Queue->Bytes += Size;
                ++Items;
                Bytes += Size;
            }
            return Accepted;
        }
        // Expiry is reported rather than silently discarded: the caller retires the exact
        // endpoint when essential unsent state has aged out, instead of continuing with a hole.
        struct FDelivery { T* Data; double Added; };
        // Amortize the lock across a small round-robin batch. The last item
        // may cross the byte budget exactly as it can with single-item pops.
        size_t PopBatch(FDelivery* Output, size_t Capacity, uint64_t ByteBudget)
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            size_t Written = 0;
            while (Written < Capacity && ByteBudget && !Active.empty())
            {
                const uint64_t Peer = Active.front();
                Active.pop_front();
                auto It = Peers.find(Peer);
                auto& Queue = It->second;
                FEntry& Entry = Queue.Entries[Queue.Head++];
                --Items;
                Bytes -= Entry.Bytes;
                Queue.Bytes -= Entry.Bytes;
                ByteBudget -= (std::min)(ByteBudget, Entry.Bytes);
                Output[Written++] = {Entry.Data.release(), Entry.Added};
                if (!Queue.Count()) Peers.erase(It);
                else Active.push_back(Peer);
            }
            return Written;
        }
        T* Pop(double Now, double MaxAge, bool& Expired)
        {
            FDelivery Entry;
            if (!PopBatch(&Entry, 1, UINT64_MAX)) return nullptr;
            Expired = IsExpired(Entry.Added, Now, MaxAge);
            return Entry.Data;
        }
        void Close()
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            Closed = true;
            Peers.clear();
            Active.clear();
            Items = Bytes = 0;
        }
        uint64_t Num()
        {
            std::lock_guard<std::mutex> Lock(Mutex);
            return Items;
        }
    };
}
