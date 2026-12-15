// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Interfaces/IPv4/IPv4Address.h"
#include "TsRepArchive.h"
#include "TsRepProtocal.h"
#include "Enums/TsRepEnums.h"
#include "TsRepEndpoint.h"
#include "TsRepRouterProtocol.h"

// Pure wire-compatibility decisions, split out of the socket-owning runnables so they can be
// unit-tested without a live thread, socket, or world. Both functions here exist because remote
// bytes were previously treated as program invariants; see the automation tests in
// Private/Tests/TsRepWireCompatTests.cpp for the exact regressions they lock down.

// ---------------------------------------------------------------------------------------------
// Msg_ClientReliabilityReport (C2S, type 33) payload.
// ---------------------------------------------------------------------------------------------
// Wire layout grew twice by APPENDING fields. Append-only is only safe for readers that treat the
// appended groups as OPTIONAL: a client binary older than the DS sends a SHORT report, and reading
// its missing tail unconditionally trips the FTsRepReader out-of-bounds ensure, causing a ~1.8s
// StackWalkAndDump on the receive thread that also marks the reader exhausted, discarding the
// fields that WERE present. Groups, in wire order:
//   core      6 x uint64  Gap / LargeGap / OutOfOrder / Deadlock / Expected / Missing
//   objdata   4 x uint64  appended 2026-06-25
//   gauge     1 x uint8   appended 2026-07-24
struct FTsRepClientReliabilityReport
{
	uint64 GapDelta = 0;
	uint64 LargeGapDelta = 0;
	uint64 OutOfOrderDelta = 0;
	uint64 DeadlockDelta = 0;
	uint64 ExpectedDelta = 0;
	uint64 MissingDelta = 0;
	uint64 ObjResolvedDelta = 0;
	uint64 ObjStaleDelta = 0;
	uint64 ObjUnresolvedDelta = 0;
	uint64 ObjMaxWaitMs = 0;
	uint8  RealTimeLossPercent = 0;

	// False when the payload is too short to even hold the core group (truncated or corrupt
	// datagram, never a version difference). Caller must discard the whole report.
	bool bValid = false;
	// Which optional groups were actually present. False means "sender predates that append",
	// i.e. the corresponding fields are left at 0 and were not reported.
	bool bHasObjDataFields = false;
	bool bHasLossGauge = false;

	// True when any optional group was absent, meaning the sender's binary is older than this reader's.
	bool IsLegacySender() const { return bValid && (!bHasObjDataFields || !bHasLossGauge); }
};

namespace TsRepWireCompat
{
	FORCEINLINE bool TryParseIPv4(const FString& Text, FIPv4Address& OutAddress)
	{
		OutAddress = FIPv4Address(0);
		TArray<FString> Octets;
		Text.ParseIntoArray(Octets, TEXT("."), false);
		if (Octets.Num() != 4)
		{
			return false;
		}

		uint32 Value = 0;
		for (const FString& Octet : Octets)
		{
			if (Octet.IsEmpty() || Octet.Len() > 3)
			{
				return false;
			}
			uint32 OctetValue = 0;
			for (const TCHAR Character : Octet)
			{
				if (Character < TEXT('0') || Character > TEXT('9'))
				{
					return false;
				}
				OctetValue = OctetValue * 10u + static_cast<uint32>(Character - TEXT('0'));
				if (OctetValue > 255u)
				{
					return false;
				}
			}
			Value = (Value << 8) | OctetValue;
		}
		OutAddress = FIPv4Address(Value);
		return true;
	}

	// Legacy records are diagnostic/test fixtures only. Never pass these packed values to v3
	// identity maps. A future rollout adapter needs an isolated listener and its own route table.
	namespace LegacyIPv4Endpoint
	{
	static constexpr int32 EndpointPortBitShift = 16;
	static constexpr uint64 EndpointPortMask = 0xFFFFull;
	FORCEINLINE bool TryPackEndpoint(const FIPv4Address& Address, const uint16 Port, PLAYER_UNIQUE_TYPE& OutPlayerId)
	{
		OutPlayerId = 0;
		if (Port == 0)
		{
			return false;
		}
		OutPlayerId = (static_cast<PLAYER_UNIQUE_TYPE>(Address.Value) << EndpointPortBitShift) |
			static_cast<PLAYER_UNIQUE_TYPE>(Port);
		return OutPlayerId != 0;
	}

	FORCEINLINE bool TryPackEndpoint(const FString& Ip, const uint16 Port, PLAYER_UNIQUE_TYPE& OutPlayerId)
	{
		OutPlayerId = 0;
		FIPv4Address Address;
		return TryParseIPv4(Ip, Address) && TryPackEndpoint(Address, Port, OutPlayerId);
	}

	FORCEINLINE void UnpackEndpoint(const PLAYER_UNIQUE_TYPE PlayerId, FIPv4Address& OutAddress, uint16& OutPort)
	{
		OutPort = static_cast<uint16>(PlayerId & EndpointPortMask);
		OutAddress = FIPv4Address(static_cast<uint32>(PlayerId >> EndpointPortBitShift));
	}
	}

	static constexpr SIZE_T ReliabilityReportCoreBytes    = 6 * sizeof(uint64);
	static constexpr SIZE_T ReliabilityReportObjDataBytes = 4 * sizeof(uint64);
	static constexpr SIZE_T ReliabilityReportGaugeBytes   = sizeof(uint8);

	// Version and mandatory capabilities of the TsRep gameplay wire format. Keep this independent
	// from Unreal's network checksum and from the endpoint-control-frame versions below: those only
	// describe their own framing, while this value covers the custom replication codec understood by
	// both peers. Bump the protocol version for a non-negotiable wire-layout change. Add independently
	// deployable behavior as a feature bit and require it only when every compatible peer must support it.
	//
	// The protocol revision selects the replication codec. A feature bit alone cannot prove that a
	// later revision still uses this codec, so admit only the exact implemented revision. Retain the
	// window-shaped helpers for existing diagnostic/admission call sites, but clamp both boundaries
	// to the local revision even when an old caller supplies a non-zero window. A future rollout that
	// needs mixed revisions must explicitly negotiate a codec and test the actual binary pair.
	static constexpr uint32 TsRepProtocolVersion = 3;
	static constexpr uint32 TsRepDefaultProtocolCompatibilityWindow = 0;
	static constexpr uint64 TsRepFeature_SchemaEnvelope = 1ull << 0;
	static constexpr uint64 TsRepFeature_WireSession = 1ull << 1;
	static constexpr uint64 TsRepRequiredFeatureBits =
		TsRepFeature_SchemaEnvelope | TsRepFeature_WireSession;
	static constexpr uint64 TsRepFeature_DetailedIncompatibleServerReason = 1ull << 2;
	static constexpr uint64 TsRepFeature_OpaquePlayerIdentity = 1ull << 3;
	// v3 C2S RPCs and their ACKs carry a non-reused uint32 receipt ID.
	static constexpr uint64 TsRepFeature_ReliableRPCReceipt32 = 1ull << 4;
	static constexpr uint64 TsRepFeature_RouterPortAdvertised = 1ull << 5;
	// Optional live full-packet codec. A v3 peer without the bit keeps the original bunch stream.
	static constexpr uint64 TsRepFeature_LZ4Bunches = 1ull << 6;
	// LZ4 blocks with a reversible byte shuffle across repeated bunches.
	static constexpr uint64 TsRepFeature_ShuffledBunches = 1ull << 7;
	static constexpr uint64 TsRepAdvertisedFeatureBits =
		TsRepRequiredFeatureBits | TsRepFeature_DetailedIncompatibleServerReason | TsRepFeature_OpaquePlayerIdentity |
		TsRepFeature_ReliableRPCReceipt32 | TsRepFeature_LZ4Bunches | TsRepFeature_ShuffledBunches;
	static constexpr uint64 TsRepRequiredFeatureBitsV3 =
		TsRepRequiredFeatureBits | TsRepFeature_OpaquePlayerIdentity | TsRepFeature_ReliableRPCReceipt32;
	// The first protocol revision whose 64-bit identity field is a server-assigned opaque id.
	// In v2 that field is an IPv4 address packed with a port, so a v2 peer must never be
	// accepted even if it advertises TsRepFeature_OpaquePlayerIdentity: doing so would let an
	// endpoint be reinterpreted as a PlayerId (plan section 3, RMT-IPv6-003, T05). The
	// compatibility range may therefore never open below this floor.
	static constexpr uint32 TsRepOpaqueIdentityMinimumProtocolVersion = 3;
	static constexpr SIZE_T ServerSessionControlFrameBytes = sizeof(uint8) + sizeof(uint64);
	REPMULTITHREADS_API uint32 GetProtocolCompatibilityWindow();

	FORCEINLINE uint32 GetMinimumCompatibleProtocolVersion(const uint32 CompatibilityWindow)
	{
		(void)CompatibilityWindow;
		return TsRepProtocolVersion;
	}

	FORCEINLINE uint32 GetMinimumCompatibleProtocolVersion()
	{
		return GetMinimumCompatibleProtocolVersion(GetProtocolCompatibilityWindow());
	}

	FORCEINLINE uint32 GetMaximumCompatibleProtocolVersion(const uint32 CompatibilityWindow)
	{
		(void)CompatibilityWindow;
		return TsRepProtocolVersion;
	}

	FORCEINLINE uint32 GetMaximumCompatibleProtocolVersion()
	{
		return GetMaximumCompatibleProtocolVersion(GetProtocolCompatibilityWindow());
	}

	FORCEINLINE uint32 GetProtocolRevisionDistance(
		const uint32 ProtocolVersionA,
		const uint32 ProtocolVersionB)
	{
		return ProtocolVersionA >= ProtocolVersionB
			? ProtocolVersionA - ProtocolVersionB
			: ProtocolVersionB - ProtocolVersionA;
	}

	// Return only the number of revisions outside the implemented revision. A matching peer returns
	// zero, so callers can distinguish a version mismatch from a missing mandatory feature bit.
	FORCEINLINE uint32 GetProtocolRevisionOverflow(
		const uint32 ProtocolVersion,
		const uint32 CompatibilityWindow)
	{
		const uint32 MinimumVersion = GetMinimumCompatibleProtocolVersion(CompatibilityWindow);
		const uint32 MaximumVersion = GetMaximumCompatibleProtocolVersion(CompatibilityWindow);
		if (ProtocolVersion < MinimumVersion)
		{
			return MinimumVersion - ProtocolVersion;
		}
		if (ProtocolVersion > MaximumVersion)
		{
			return ProtocolVersion - MaximumVersion;
		}
		return 0;
	}

	FORCEINLINE uint32 GetProtocolRevisionOverflow(const uint32 ProtocolVersion)
	{
		return GetProtocolRevisionOverflow(ProtocolVersion, GetProtocolCompatibilityWindow());
	}

	FORCEINLINE bool IsProtocolVersionWithinCompatibilityWindow(
		const uint32 ProtocolVersion,
		const uint32 CompatibilityWindow)
	{
		return ProtocolVersion >= GetMinimumCompatibleProtocolVersion(CompatibilityWindow) &&
			ProtocolVersion <= GetMaximumCompatibleProtocolVersion(CompatibilityWindow);
	}

	FORCEINLINE bool IsProtocolVersionWithinCompatibilityWindow(const uint32 ProtocolVersion)
	{
		return IsProtocolVersionWithinCompatibilityWindow(
			ProtocolVersion, GetProtocolCompatibilityWindow());
	}

	FORCEINLINE bool IsCompatibleProtocol(
		const uint32 ProtocolVersion,
		const uint64 FeatureBits,
		const uint32 CompatibilityWindow)
	{
		return IsProtocolVersionWithinCompatibilityWindow(ProtocolVersion, CompatibilityWindow) &&
			(FeatureBits & TsRepRequiredFeatureBitsV3) == TsRepRequiredFeatureBitsV3;
	}

	FORCEINLINE bool IsCompatibleProtocol(
		const uint32 ProtocolVersion,
		const uint64 FeatureBits)
	{
		return IsCompatibleProtocol(
			ProtocolVersion, FeatureBits, GetProtocolCompatibilityWindow());
	}

	FORCEINLINE bool ParseServerSessionControlFrame(
		const void* Data,
		const SIZE_T DataSize,
		uint8& OutMarker,
		uint64& OutWireSessionId)
	{
		OutMarker = 0;
		OutWireSessionId = 0;
		if (!Data || DataSize != ServerSessionControlFrameBytes)
		{
			return false;
		}
		FTsRepReader Reader(Data, DataSize, false);
		Reader << OutMarker;
		Reader << OutWireSessionId;
		return !Reader.HasReadError() && Reader.GetSizeLeft() == 0 &&
			OutWireSessionId != 0 &&
			(OutMarker == Msg_Heartbeat || OutMarker == ServerMarker_WatermarkMismatch);
	}

	FORCEINLINE bool IsServerSessionControlFrameForActiveSession(
		const void* Data,
		const SIZE_T DataSize,
		const uint64 ActiveWireSessionId,
		uint8& OutMarker)
	{
		uint64 ParsedWireSessionId = 0;
		return ActiveWireSessionId != 0 &&
			ParseServerSessionControlFrame(Data, DataSize, OutMarker, ParsedWireSessionId) &&
			ParsedWireSessionId == ActiveWireSessionId;
	}

	FORCEINLINE bool IsDataPacketSessionAccepted(
		const bool bReplay,
		const bool bHasWireSession,
		const uint64 ReceivedWireSessionId,
		const uint64 ActiveWireSessionId)
	{
		return bReplay || (bHasWireSession && ActiveWireSessionId != 0 &&
			ReceivedWireSessionId == ActiveWireSessionId);
	}

	FORCEINLINE bool IsFullPacketReceiveAccepted(
		const bool bParsedAnyBunch,
		const bool bBunchDesync)
	{
		return bParsedAnyBunch && !bBunchDesync;
	}

	// Deferred game-thread effects derived from an accepted client receive must remain bound to the
	// exact live receive generation. The caller serializes the decision with the client endpoint-
	// handshake mutex; this pure predicate keeps the fail-closed policy directly testable.
	FORCEINLINE bool CanExecuteDeferredClientSessionAction(
		const uint32 AcceptedSessionGeneration,
		const uint32 CurrentSessionGeneration,
		const uint64 ActiveWireSessionId)
	{
		return AcceptedSessionGeneration != 0 && ActiveWireSessionId != 0 &&
			AcceptedSessionGeneration == CurrentSessionGeneration;
	}

	// A delayed payload/retry must remain in the receive epoch that admitted it. Live traffic
	// requires a proven non-zero session; replay traffic is intentionally session-less, but must
	// still remain in the same generation and must not cross into a newly-proven live session.
	FORCEINLINE bool IsDeferredClientPayloadGenerationAccepted(
		const bool bReplay,
		const uint32 ExpectedSessionGeneration,
		const uint32 CurrentSessionGeneration,
		const uint64 ActiveWireSessionId)
	{
		if (ExpectedSessionGeneration != CurrentSessionGeneration)
		{
			return false;
		}
		return bReplay
			? ActiveWireSessionId == 0
			: ExpectedSessionGeneration != 0 && ActiveWireSessionId != 0;
	}

	FORCEINLINE bool IsDeferredClientPayloadSessionAccepted(
		const bool bReplay,
		const uint32 ExpectedSessionGeneration,
		const uint32 CurrentSessionGeneration,
		const uint64 ExpectedWireSessionId,
		const uint64 ActiveWireSessionId)
	{
		if (ExpectedSessionGeneration != CurrentSessionGeneration)
		{
			return false;
		}
		return bReplay
			? ExpectedWireSessionId == 0 && ActiveWireSessionId == 0
			: ExpectedSessionGeneration != 0 && ExpectedWireSessionId != 0 &&
				ExpectedWireSessionId == ActiveWireSessionId;
	}

	FORCEINLINE bool CanCommitReceiveRecovery(
		const uint32 AcceptedSessionGeneration,
		const uint32 CurrentSessionGeneration,
		const uint64 ActiveWireSessionId)
	{
		return CanExecuteDeferredClientSessionAction(
			AcceptedSessionGeneration, CurrentSessionGeneration, ActiveWireSessionId);
	}

	FORCEINLINE bool CanCommitDeferredIncompatibleKick(
		const uint32 AcceptedSessionGeneration,
		const uint32 CurrentSessionGeneration,
		const uint64 ActiveWireSessionId,
		const bool bIncompatibleKickCommitted,
		const bool bRequireActiveWireSession = true)
	{
		if (bIncompatibleKickCommitted ||
			AcceptedSessionGeneration != CurrentSessionGeneration)
		{
			return false;
		}
		return !bRequireActiveWireSession ||
			(AcceptedSessionGeneration != 0 && ActiveWireSessionId != 0);
	}

	FORCEINLINE bool IsBufferedPayloadSessionAccepted(
		const bool bPlayingReplay,
		const uint64 PayloadWireSessionId,
		const uint64 ActiveWireSessionId)
	{
		return bPlayingReplay
			? PayloadWireSessionId == 0
			: ActiveWireSessionId != 0 && PayloadWireSessionId == ActiveWireSessionId;
	}

	// Every property payload is framed before it reaches a decoder. This is intentionally a small,
	// fixed-width prefix: it lets the receiver prove that its ordered property table is identical to
	// the sender's before any type-dependent bytes are consumed.
	static constexpr uint8 SchemaEnvelopeVersion = 1;
	static constexpr SIZE_T SchemaEnvelopeHeaderBytes =
		sizeof(uint8) + sizeof(uint16) + sizeof(uint64);

	enum class ESchemaEnvelopeResult : uint8
	{
		Valid,
		Malformed,
		Mismatch,
	};

	static constexpr int32 DecodeFailureKickTryCount = 2;
	static constexpr uint32 SchemaEnvelopeFailureKickCount = 3;

	FORCEINLINE bool ShouldEscalateApplyFailure(
		const ETsRepApplyOutcome Outcome,
		const int32 ZeroBasedTryCount)
	{
		return Outcome == ETsRepApplyOutcome::DecodeFailed &&
			ZeroBasedTryCount >= DecodeFailureKickTryCount;
	}

	FORCEINLINE bool ShouldEscalateSchemaEnvelopeFailure(
		const ESchemaEnvelopeResult Result,
		const bool bLocalSchemaFinalized,
		const uint32 ConsecutiveFailureCount)
	{
		return bLocalSchemaFinalized && Result != ESchemaEnvelopeResult::Valid &&
			ConsecutiveFailureCount >= SchemaEnvelopeFailureKickCount;
	}

	struct FSchemaEnvelopeView
	{
		uint8 FormatVersion = 0;
		uint16 PropertyCount = 0;
		uint64 Fingerprint = 0;
		const uint8* Payload = nullptr;
		SIZE_T PayloadBytes = 0;
	};

	// AddNetType only grows an archive. A remote count greater than the current local count therefore
	// proves the local table is still incomplete, even if an earlier generation had already validated.
	// Equal/lower counts cannot become a match through further additions and may safely consume the
	// bounded mismatch budget. Malformed headers carry no usable count, so only an explicitly
	// finalized current epoch may escalate them; a format-version mismatch is schema-independent.
	FORCEINLINE bool IsLocalSchemaFinalizedForEnvelopeFailure(
		const FTsRepArchive& Archive,
		const FSchemaEnvelopeView& View)
	{
		if (View.FormatVersion != 0 && View.FormatVersion != SchemaEnvelopeVersion)
		{
			return true;
		}
		if (View.PropertyCount > 0)
		{
			return Archive.GetPropertiesCount() >= static_cast<int32>(View.PropertyCount);
		}
		return Archive.IsWireSchemaFinalized();
	}

	FORCEINLINE bool WriteSchemaEnvelope(
		const FTsRepArchive& Archive,
		const void* Payload,
		const SIZE_T PayloadBytes,
		FTsRepWriter& OutWriter)
	{
		OutWriter.Reset();
		const int32 PropertyCount = Archive.GetPropertiesCount();
		if (!Payload || PayloadBytes == 0 || PropertyCount <= 0 ||
			PropertyCount > TNumericLimits<uint16>::Max())
		{
			return false;
		}

		const uint8 FormatVersion = SchemaEnvelopeVersion;
		const uint16 WirePropertyCount = static_cast<uint16>(PropertyCount);
		const uint64 Fingerprint = Archive.GetWireSchemaFingerprint();
		OutWriter.Reserve(SchemaEnvelopeHeaderBytes + PayloadBytes);
		OutWriter << FormatVersion;
		OutWriter << WirePropertyCount;
		OutWriter << Fingerprint;
		OutWriter.CopyFrom(Payload, PayloadBytes);
		const bool bWritten = !OutWriter.HasOverflowed() &&
			OutWriter.GetDataSize() == SchemaEnvelopeHeaderBytes + PayloadBytes;
		if (bWritten)
		{
			Archive.MarkWireSchemaFinalized();
		}
		return bWritten;
	}

	FORCEINLINE ESchemaEnvelopeResult ValidateSchemaEnvelope(
		const FTsRepArchive& Archive,
		const void* Data,
		const SIZE_T DataSize,
		FSchemaEnvelopeView& OutView)
	{
		OutView = FSchemaEnvelopeView{};
		if (!Data || DataSize <= SchemaEnvelopeHeaderBytes)
		{
			return ESchemaEnvelopeResult::Malformed;
		}

		FTsRepReader Reader(Data, DataSize, false);
		Reader << OutView.FormatVersion;
		Reader << OutView.PropertyCount;
		Reader << OutView.Fingerprint;
		if (Reader.HasReadError() || Reader.GetSizeLeft() == 0)
		{
			OutView.Payload = nullptr;
			OutView.PayloadBytes = 0;
			return ESchemaEnvelopeResult::Malformed;
		}

		OutView.Payload = static_cast<const uint8*>(Reader.GetCurrentData());
		OutView.PayloadBytes = Reader.GetSizeLeft();
		if (OutView.FormatVersion != SchemaEnvelopeVersion ||
			OutView.PropertyCount != static_cast<uint16>(Archive.GetPropertiesCount()) ||
			OutView.Fingerprint != Archive.GetWireSchemaFingerprint())
		{
			return ESchemaEnvelopeResult::Mismatch;
		}
		Archive.MarkWireSchemaFinalized();
		Archive.ResetWireSchemaEnvelopeFailureCount();
		return ESchemaEnvelopeResult::Valid;
	}

	// Primary-connection-addressed bootstrap frame. The secret is generated once for the owning
	// UNetConnection and is required on every Msg_Port request. The protocol declaration makes an
	// incompatible peer fail before either side installs secondary-endpoint admission state. Player
	// ids are opaque session identities and are not credentials; this
	// per-primary secret prevents
	// a same-address peer from consuming or replacing another client's endpoint admission state.
	// The magic reserves the frame independently of its length, so matching-but-malformed frames
	// fail closed rather than falling through to Unreal's gameplay packet parser.
	static constexpr uint64 EndpointBootstrapMagic = 0x54535245504B4559ull; // "TSREPKEY"
	static constexpr uint8 EndpointBootstrapVersion = 3;
	// 默认端口继续发送 v3；仅非默认端口使用 v4，旧客户端会明确拒绝而非连错端口。
	static constexpr uint8 EndpointBootstrapRouterPortVersion = 4;
	static constexpr SIZE_T EndpointBootstrapFrameBytes =
		sizeof(uint64) + sizeof(uint8) + sizeof(uint64) + sizeof(FGuid) +
		sizeof(uint32) + sizeof(uint64);
	static constexpr SIZE_T EndpointBootstrapRouterPortFrameBytes = EndpointBootstrapFrameBytes + sizeof(uint16);

	enum class EEndpointBootstrapFrameResult : uint8
	{
		NotBootstrap,
		Valid,
		Incompatible,
		Malformed,
	};

	struct FEndpointBootstrapFrame
	{
		uint8 FrameVersion = 0;
		uint64 PlayerId = 0;
		FGuid Secret;
		uint32 ProtocolVersion = 0;
		uint64 FeatureBits = 0;
		uint16 RouterPort = 9527;
	};

	FORCEINLINE EEndpointBootstrapFrameResult ParseEndpointBootstrapFrame(
		const void* Data,
		const SIZE_T DataSize,
		FEndpointBootstrapFrame& OutFrame,
		const uint32 CompatibilityWindow)
	{
		OutFrame = FEndpointBootstrapFrame{};
		if (!Data || DataSize < sizeof(uint64))
		{
			return EEndpointBootstrapFrameResult::NotBootstrap;
		}

		FTsRepReader PrefixReader(Data, DataSize, false);
		uint64 Magic = 0;
		PrefixReader << Magic;
		if (PrefixReader.HasReadError() || Magic != EndpointBootstrapMagic)
		{
			return EEndpointBootstrapFrameResult::NotBootstrap;
		}
		if (DataSize < sizeof(uint64) + sizeof(uint8))
		{
			return EEndpointBootstrapFrameResult::Malformed;
		}

		uint8 Version = 0;
		PrefixReader << Version;
		OutFrame.FrameVersion = Version;
		if (PrefixReader.HasReadError())
		{
			return EEndpointBootstrapFrameResult::Malformed;
		}
		// Once the magic identifies this as a bootstrap frame, an old or otherwise unsupported
		// control-frame version is a peer incompatibility, not random malformed gameplay input.
		const bool bAdvertisedPort = Version == EndpointBootstrapRouterPortVersion;
		if (Version != EndpointBootstrapVersion && !bAdvertisedPort && DataSize != EndpointBootstrapFrameBytes)
		{
			return EEndpointBootstrapFrameResult::Incompatible;
		}
		if (DataSize != (bAdvertisedPort ? EndpointBootstrapRouterPortFrameBytes : EndpointBootstrapFrameBytes))
		{
			return EEndpointBootstrapFrameResult::Malformed;
		}

		FTsRepReader Reader(Data, DataSize, false);
		Reader << Magic;
		Reader << Version;
		Reader << OutFrame.PlayerId;
		Reader << OutFrame.Secret;
		Reader << OutFrame.ProtocolVersion;
		Reader << OutFrame.FeatureBits;
		if (bAdvertisedPort) Reader << OutFrame.RouterPort;
		if ((bAdvertisedPort && (!(OutFrame.FeatureBits & TsRepFeature_RouterPortAdvertised) || !OutFrame.RouterPort)) ||
			(!bAdvertisedPort && (OutFrame.FeatureBits & TsRepFeature_RouterPortAdvertised)))
		{
			OutFrame = FEndpointBootstrapFrame{};
			return EEndpointBootstrapFrameResult::Malformed;
		}
		if (Reader.HasReadError() || OutFrame.PlayerId == 0 || !OutFrame.Secret.IsValid())
		{
			OutFrame = FEndpointBootstrapFrame{};
			return EEndpointBootstrapFrameResult::Malformed;
		}
		if ((Version != EndpointBootstrapVersion && !bAdvertisedPort) || !IsCompatibleProtocol(
			OutFrame.ProtocolVersion, OutFrame.FeatureBits, CompatibilityWindow))
		{
			return EEndpointBootstrapFrameResult::Incompatible;
		}
		return EEndpointBootstrapFrameResult::Valid;
	}

	FORCEINLINE EEndpointBootstrapFrameResult ParseEndpointBootstrapFrame(
		const void* Data,
		const SIZE_T DataSize,
		FEndpointBootstrapFrame& OutFrame)
	{
		return ParseEndpointBootstrapFrame(
			Data, DataSize, OutFrame, GetProtocolCompatibilityWindow());
	}

	// Primary-connection-addressed control frame used to deliver the secondary-endpoint proof.
	// It travels as an out-of-band UDP datagram, so the client request nonce is mandatory: a frame
	// induced by another peer claiming this player's id must not be accepted by the real client.
	// The magic reserves the frame independently of its length: once the prefix matches, malformed
	// or mixed-version bytes must fail closed instead of falling through as gameplay data.
	static constexpr uint64 EndpointChallengeMagic = 0x545352455043484Cull; // "TSREPCHL"
	static constexpr uint8 EndpointChallengeVersion = 2;
	static constexpr SIZE_T LegacyEndpointHelloFrameBytes = sizeof(uint16) + sizeof(uint8);
	static constexpr SIZE_T EndpointChallengeFrameBytes =
		sizeof(uint64) + sizeof(uint8) + 2 * sizeof(uint16) + sizeof(uint8) +
		sizeof(uint64) + sizeof(FGuid);

	FORCEINLINE bool IsLegacyEndpointHelloFrame(const SIZE_T DataSize)
	{
		return DataSize == LegacyEndpointHelloFrameBytes;
	}

	enum class EEndpointChallengeFrameResult : uint8
	{
		NotChallenge,
		Valid,
		Malformed,
	};

	struct FEndpointChallengeFrame
	{
		uint16 DSPort = 0;
		uint16 ObservedPort = 0;
		uint8 Watermark = 0;
		uint64 RequestNonce = 0;
		FGuid Challenge;
	};

	FORCEINLINE bool TryConsumeEndpointRequestNonce(
		TAtomic<uint64>& PendingRequestNonce,
		const uint64 ReceivedRequestNonce)
	{
		if (ReceivedRequestNonce == 0)
		{
			return false;
		}
		uint64 ExpectedNonce = ReceivedRequestNonce;
		return PendingRequestNonce.CompareExchange(ExpectedNonce, 0);
	}

	FORCEINLINE EEndpointChallengeFrameResult ParseEndpointChallengeFrame(
		const void* Data,
		const SIZE_T DataSize,
		const uint16 ExpectedDSPort,
		FEndpointChallengeFrame& OutFrame)
	{
		OutFrame = FEndpointChallengeFrame{};
		if (!Data || DataSize < sizeof(uint64))
		{
			return EEndpointChallengeFrameResult::NotChallenge;
		}

		FTsRepReader PrefixReader(Data, DataSize, false);
		uint64 Magic = 0;
		PrefixReader << Magic;
		if (PrefixReader.HasReadError() || Magic != EndpointChallengeMagic)
		{
			return EEndpointChallengeFrameResult::NotChallenge;
		}
		if (DataSize != EndpointChallengeFrameBytes)
		{
			return EEndpointChallengeFrameResult::Malformed;
		}

		FTsRepReader Reader(Data, DataSize, false);
		uint8 Version = 0;
		Reader << Magic;
		Reader << Version;
		Reader << OutFrame.DSPort;
		Reader << OutFrame.ObservedPort;
		Reader << OutFrame.Watermark;
		Reader << OutFrame.RequestNonce;
		Reader << OutFrame.Challenge;
		if (Reader.HasReadError() || Version != EndpointChallengeVersion ||
			OutFrame.DSPort == 0 || OutFrame.DSPort != ExpectedDSPort ||
			OutFrame.ObservedPort == 0 || OutFrame.RequestNonce == 0 ||
			!OutFrame.Challenge.IsValid())
		{
			OutFrame = FEndpointChallengeFrame{};
			return EEndpointChallengeFrameResult::Malformed;
		}
		return EEndpointChallengeFrameResult::Valid;
	}

	// RouterMsg_SlaveUniversalDataBatch is an intra-host protocol. Keep these limits fixed on both
	// sender and receiver: a runtime CVar may make the sender's batches smaller, but never expands
	// what a receiver accepts. Eight records retains most of the syscall reduction while bounding
	// the synchronous work represented by one UDP datagram.
	static constexpr SIZE_T UniversalRecordHeaderBytes =
		sizeof(ERouterTransferDataType) + sizeof(uint16) + sizeof(NETWORK_GUID_TYPE_OVERRIDE);
	static constexpr SIZE_T UniversalBatchMaxDatagramBytes = 1200;
	static constexpr uint16 UniversalBatchMaxRecords = 8;
	static constexpr bool UniversalBatchDefaultEnabled = false;
	static constexpr SIZE_T UniversalBatchOuterPrefixBytes =
		TsRepRouterProtocol::SlavePrefixBytes;

	struct FValidatedSlaveMessage
	{
		uint16 DSPort = 0;
		uint16 SlavePort = 0;
		uint16 BatchRecordCount = 0;
        FGuid Instance;
        FGuid LordInstance;
        uint64 RegistrationSequence = 0;
	};

	struct FValidatedClientDatagram
	{
		ERouterMsgType RouterMsgType = RouterMsg_ClientHeartbeat;
		EClientSendMessageType ClientMessageType = Msg_None;
		uint16 DSPort = 0;
		uint16 ServerPort = 0;
		uint32 ProtocolVersion = 0;
		uint64 FeatureBits = 0;
		uint64 PlayerId = 0;
		uint64 WireSessionId = 0;
		bool bHasCRC = false;
		bool bHasWireSession = false;
	};

	// FInternetAddr::GetIp and FIPv4Address::Value use the same representation. Slave-to-Lord
	// traffic is generated locally and targets 127.0.0.1, so accepting it from any public source
	// would let an unauthenticated peer create/replace SlaveInfos entries.
	FORCEINLINE bool IsAllowedSlaveSource(const FTsRepEndpointKey& Source)
	{
		return Source.IsIPv4() && Source.Port != 0 && Source.Address[0] == 127 &&
			Source.Address[1] == 0 && Source.Address[2] == 0 && Source.Address[3] == 1;
	}
	FORCEINLINE bool IsAllowedSlaveSource(const uint32 SourceIPv4)
	{
		return SourceIPv4 == FIPv4Address::InternalLoopback.Value;
	}

	// Msg_Port may start admission but never establishes identity by itself. Every established-client
	// message must come from the exact installed UDP endpoint. Msg_HandShake is additionally allowed
	// while that identity has a challenge pending from its authenticated primary connection. The
	// one-time proof binds the datagram's actual source endpoint only after the challenge matches.
	FORCEINLINE bool CanDispatchClientMessage(
		const EClientSendMessageType MessageType,
		const bool bKnownClient,
		const bool bEndpointMatches,
		const bool bPendingChallenge,
		const bool bHasWireSession = false,
		const bool bWireSessionMatches = false)
	{
		if (MessageType == Msg_Port)
		{
			return !bHasWireSession;
		}
		if (MessageType == Msg_HandShake)
		{
			return bHasWireSession &&
				((bEndpointMatches && bWireSessionMatches) || bPendingChallenge);
		}
		return bKnownClient && bEndpointMatches && bHasWireSession && bWireSessionMatches;
	}

	enum class EEndpointProofAction : uint8
	{
		Reject,
		PublishConsumedChallenge,
		DuplicateNoOp,
	};

	// A repeated proof for an already active exact endpoint/wire is allowed on the
	// public socket, but it must never replay AcceptConnection fanout or mutate route state.
	FORCEINLINE EEndpointProofAction ClassifyEndpointProof(
		const bool bConsumedChallenge,
		const bool bEndpointAuthenticated,
		const bool bWireSessionMatches)
	{
		if (bConsumedChallenge)
		{
			return EEndpointProofAction::PublishConsumedChallenge;
		}
		return bEndpointAuthenticated && bWireSessionMatches
			? EEndpointProofAction::DuplicateNoOp
			: EEndpointProofAction::Reject;
	}

	// Validates the complete public client-to-router datagram without consuming a production reader.
	// A flagged CRC remains verified by the slave DS according to its existing enforce/breaker policy;
	// this preflight only removes the trailer from structural byte counts so it cannot satisfy a
	// missing payload field. The current compatible wire layout always reserves one watermark byte in
	// client-message frames; the compatibility parameter remains for call-site stability but cannot
	// change wire layout.
	FORCEINLINE bool ValidateClientDatagram(
		const void* Data,
		const SIZE_T DatagramBytes,
		const bool /*bWatermarkEnabled*/,
		FValidatedClientDatagram& OutMessage)
	{
		OutMessage = FValidatedClientDatagram{};
		if (DatagramBytes > TsRepRouterProtocol::MaxPublicDatagram) return false;
		if (!Data || DatagramBytes < sizeof(uint8))
		{
			return false;
		}

		const uint8* Datagram = static_cast<const uint8*>(Data);
		const uint8 RawRouterMsgType = Datagram[0];
		const bool bHasCRC = (RawRouterMsgType & TSREP_ROUTERMSG_HASCRC_FLAG) != 0;
		const bool bHasWireSession =
			(RawRouterMsgType & TSREP_ROUTERMSG_HAS_WIRE_SESSION_FLAG) != 0;
		const ERouterMsgType RouterMsgType = static_cast<ERouterMsgType>(
			RawRouterMsgType & TSREP_ROUTERMSG_KIND_MASK);
		const SIZE_T TrailerBytes = bHasCRC ? sizeof(uint16) : 0;
		if ((RouterMsgType != RouterMsg_ClientHeartbeat && RouterMsgType != RouterMsg_ClientMessage) ||
			DatagramBytes < sizeof(uint8) + TrailerBytes)
		{
			return false;
		}

		const SIZE_T BodyBytes = DatagramBytes - sizeof(uint8) - TrailerBytes;
		const uint8* BodyData = Datagram + sizeof(uint8);
		FValidatedClientDatagram ValidatedMessage;
		ValidatedMessage.RouterMsgType = RouterMsgType;
		ValidatedMessage.bHasCRC = bHasCRC;
		ValidatedMessage.bHasWireSession = bHasWireSession;
		FTsRepReader BodyReader(BodyData, BodyBytes, false);
		if (bHasWireSession)
		{
			BodyReader << ValidatedMessage.WireSessionId;
			if (BodyReader.HasReadError() || ValidatedMessage.WireSessionId == 0)
			{
				return false;
			}
		}

		if (RouterMsgType == RouterMsg_ClientHeartbeat)
		{
			constexpr SIZE_T HeartbeatPayloadBytes = 2 * sizeof(uint16) + sizeof(uint64);
			if (!bHasWireSession || BodyReader.GetSizeLeft() != HeartbeatPayloadBytes)
			{
				return false;
			}
			BodyReader << ValidatedMessage.DSPort;
			BodyReader << ValidatedMessage.ServerPort;
			BodyReader << ValidatedMessage.PlayerId;
			if (BodyReader.HasReadError() || ValidatedMessage.DSPort == 0 ||
				ValidatedMessage.ServerPort == 0 || ValidatedMessage.PlayerId == 0)
			{
				return false;
			}
			OutMessage = ValidatedMessage;
			return true;
		}

		// Common body: [wire session] DSPort, watermark, client message type, server port, player id.
		// The opaque PlayerId is part of every v3 client frame, so it belongs in the minimum length.
		const SIZE_T CommonBodyBytes = (bHasWireSession ? sizeof(uint64) : 0) + sizeof(uint16) +
			sizeof(uint8) +
			sizeof(EClientSendMessageType) + sizeof(uint16) + sizeof(uint64);
		if (BodyBytes < CommonBodyBytes)
		{
			return false;
		}

		BodyReader << ValidatedMessage.DSPort;
		uint8 Watermark = 0;
		BodyReader << Watermark;
		BodyReader << ValidatedMessage.ClientMessageType;
		BodyReader << ValidatedMessage.ServerPort;
		BodyReader << ValidatedMessage.PlayerId;
		if (BodyReader.HasReadError() || ValidatedMessage.DSPort == 0 ||
			ValidatedMessage.ServerPort == 0 || ValidatedMessage.PlayerId == 0)
		{
			return false;
		}
		const bool bBootstrapRequest = ValidatedMessage.ClientMessageType == Msg_Port;
		if (bBootstrapRequest == bHasWireSession)
		{
			// Msg_Port is the one session-less frame. The challenge proof and every established
			// message carry either the prospective request nonce or the active wire session.
			return false;
		}

		SIZE_T MinimumSpecificBytes = 0;
		switch (ValidatedMessage.ClientMessageType)
		{
		case Msg_ObjResyncRequest:
			{
				uint32 RequestId = 0;
				if (BodyReader.GetSizeLeft() != sizeof(RequestId)) return false;
				BodyReader << RequestId;
				if (!RequestId || BodyReader.HasReadError()) return false;
				break;
			}
		case Msg_HandShake:
			MinimumSpecificBytes = sizeof(FGuid);
			break;
		case Msg_Port:
			{
				// Msg_Port specific: advertised port, request nonce, bootstrap secret, protocol
				// version, feature bits. The opaque PlayerId travels exactly once, in the common
				// body above, matching what ClientSendMessage writes.
				MinimumSpecificBytes = sizeof(uint16) + sizeof(uint64) + sizeof(FGuid) +
					sizeof(uint32) + sizeof(uint64);
				if (BodyReader.GetSizeLeft() < MinimumSpecificBytes)
				{
					return false;
				}
				FTsRepReader PortReader(
					BodyReader.GetCurrentData(), BodyReader.GetSizeLeft(), false);
				uint16 AdvertisedPort = 0;
				uint64 RequestNonce = 0;
				FGuid BootstrapSecret;
				PortReader << AdvertisedPort;
				PortReader << RequestNonce;
				PortReader << BootstrapSecret;
				PortReader << ValidatedMessage.ProtocolVersion;
				PortReader << ValidatedMessage.FeatureBits;
				if (PortReader.HasReadError() || RequestNonce == 0 || !BootstrapSecret.IsValid() ||
					!IsCompatibleProtocol(
						ValidatedMessage.ProtocolVersion,
						ValidatedMessage.FeatureBits))
				{
					return false;
				}
				break;
			}
		case Msg_GlobalAck:
		case Msg_PlayerSpecifyAck:
		case Msg_RawDataPacketIDMissingCheck:
		case Msg_DividedPacketIDMissing:
		case Msg_DividedPacketIDAcked:
			MinimumSpecificBytes = sizeof(uint16);
			break;
		case Msg_ObjSpecifyAck:
		case Msg_NetGUIDAck:
		case Msg_NetGUIDNotAck:
			MinimumSpecificBytes = sizeof(uint16) + sizeof(NETWORK_GUID_TYPE_OVERRIDE);
			break;
		case Msg_ClientReliabilityReport:
			MinimumSpecificBytes = ReliabilityReportCoreBytes;
			break;
		case Msg_ServerRPC:
		case Msg_ObjServerRPC:
			{
				constexpr SIZE_T RpcCommonBytes = sizeof(NETWORK_GUID_TYPE_OVERRIDE) +
					sizeof(uint16) + sizeof(ETsRPCReliability);
				if (BodyReader.GetSizeLeft() < RpcCommonBytes)
				{
					return false;
				}
				FTsRepReader RpcReader(
					BodyReader.GetCurrentData(), BodyReader.GetSizeLeft(), false);
				FNetworkGUID NetGUID;
				uint16 MsgId = 0;
				ETsRPCReliability Reliability = ETsRPCReliability::Unreliable;
				RpcReader << NetGUID;
				RpcReader << MsgId;
				RpcReader << Reliability;
				if (Reliability != ETsRPCReliability::Unreliable && Reliability != ETsRPCReliability::ReliableToAll &&
					Reliability != ETsRPCReliability::ReliableToOwner) return false;
				MinimumSpecificBytes = RpcCommonBytes +
					(Reliability != ETsRPCReliability::Unreliable ? sizeof(uint32) : 0);
				if (Reliability != ETsRPCReliability::Unreliable)
				{
					uint32 ReceiptId = 0;
					RpcReader << ReceiptId;
					if (RpcReader.HasReadError() || ReceiptId == 0) return false;
				}
				if (ValidatedMessage.ClientMessageType == Msg_ObjServerRPC)
				{
					// The remaining ObjServer payload is a GenerateRPCDataBuffer frame. Its
					// object id uses the compact tier selected from the outer target GUID,
					// followed by a uint16 function id; parameters themselves may be empty.
					const ETsRPCDataType ObjRpcType = FTsRPCTypeHelper_SelectCompactTier(
						TsRPC_ObjServer, NetGUID.ObjectId);
					const SIZE_T CompactObjectIdBytes = FTsRPCTypeHelper_Is1Byte(ObjRpcType)
						? sizeof(uint8)
						: (FTsRPCTypeHelper_Is2Byte(ObjRpcType)
							? sizeof(uint16)
							: sizeof(NETWORK_GUID_TYPE_OVERRIDE));
					MinimumSpecificBytes += CompactObjectIdBytes + sizeof(uint16);
				}
				break;
			}
		default:
			// The downstream switch has no parser for any other inner kind. Dropping it here
			// avoids treating arbitrary public input as client liveness.
			return false;
		}

		if (BodyReader.GetSizeLeft() < MinimumSpecificBytes)
		{
			return false;
		}
		// Authentication frames have a fixed wire shape. Reject old Msg_Port senders that lack the
		// bootstrap secret or protocol declaration, as well as frames with an ignored suffix, before
		// admission.
		if ((ValidatedMessage.ClientMessageType == Msg_Port ||
			ValidatedMessage.ClientMessageType == Msg_HandShake) &&
			BodyReader.GetSizeLeft() != MinimumSpecificBytes)
		{
			return false;
		}
		OutMessage = ValidatedMessage;
		return true;
	}

	FORCEINLINE bool ValidateUniversalRecord(const void* Data, const SIZE_T DataSize)
	{
		if (!Data || DataSize < UniversalRecordHeaderBytes || DataSize > TsRepRouterProtocol::MaxUniversalRecordBytes)
		{
			return false;
		}

		FTsRepReader RecordReader(Data, DataSize, false);
		ERouterTransferDataType TransferType = RouterTransfer_ObjData;
		uint16 ToDSPort = 0;
		FNetworkGUID NetGUID;
		RecordReader << TransferType;
		RecordReader << ToDSPort;
		RecordReader << NetGUID;
		if (RecordReader.HasReadError())
		{
			return false;
		}

		switch (TransferType)
		{
		case RouterTransfer_ObjData:
		case RouterTransfer_FullObjData:
		case RouterTransfer_ObjNetGUID:
		case RouterTransfer_DeNetGUID:
			return true;
		case RouterTransfer_PlayerTravel:
			return RecordReader.GetSizeLeft() >= 2 * sizeof(uint16);
		case RouterTransfer_ClientMessage:
        {
            FTsRepRouterRoute Route;
            return TsRepRouterProtocol::ReadRoute(RecordReader,Route) &&
                RecordReader.GetSizeLeft() > sizeof(uint8) &&
                RecordReader.GetSizeLeft() <= sizeof(uint8) + TsRepRouterProtocol::MaxPublicDatagram;
        }
		default:
			return false;
		}
	}

	// BatchReader must point at [RecordCount:u16], after the message kind/DSPort/SlavePort prefix.
	// Validation uses its own view and leaves BatchReader untouched for production dispatch.
	FORCEINLINE bool ValidateUniversalBatch(
		const FTsRepReader& BatchReader,
		const SIZE_T DatagramBytes,
		uint16& OutRecordCount)
	{
		OutRecordCount = 0;
		const SIZE_T BatchPayloadBytes = BatchReader.GetSizeLeft();
		if (DatagramBytes > UniversalBatchMaxDatagramBytes ||
			DatagramBytes != UniversalBatchOuterPrefixBytes + BatchPayloadBytes ||
			BatchPayloadBytes < sizeof(uint16))
		{
			return false;
		}

		FTsRepReader ValidationReader(BatchReader.GetCurrentData(), BatchPayloadBytes, false);
		uint16 RecordCount = 0;
		ValidationReader << RecordCount;
		constexpr SIZE_T MinimumFramedRecordBytes = sizeof(uint16) + UniversalRecordHeaderBytes;
		if (ValidationReader.HasReadError() || RecordCount < 2 || RecordCount > UniversalBatchMaxRecords ||
			static_cast<SIZE_T>(RecordCount) > ValidationReader.GetSizeLeft() / MinimumFramedRecordBytes)
		{
			return false;
		}

		for (uint16 RecordIndex = 0; RecordIndex < RecordCount; ++RecordIndex)
		{
			if (ValidationReader.GetSizeLeft() < sizeof(uint16))
			{
				return false;
			}
			uint16 RecordSize = 0;
			ValidationReader << RecordSize;
			if (RecordSize > ValidationReader.GetSizeLeft() ||
				!ValidateUniversalRecord(ValidationReader.GetCurrentData(), RecordSize))
			{
				return false;
			}
			ValidationReader.Jump(RecordSize);
		}

		if (ValidationReader.GetSizeLeft() != 0)
		{
			return false;
		}
		OutRecordCount = RecordCount;
		return true;
	}

	// PayloadReader points immediately after RouterMsgType. This validates the complete body before
	// ProcessSlaveMessage is allowed to create, refresh, or replace a SlaveInfos entry.
	FORCEINLINE bool ValidateSlaveMessagePayload(
		const ERouterMsgType RouterMsgType,
		const FTsRepReader& PayloadReader,
		const SIZE_T DatagramBytes,
		FValidatedSlaveMessage& OutMessage)
	{
		OutMessage = FValidatedSlaveMessage{};
		const SIZE_T PayloadBytes = PayloadReader.GetSizeLeft();
		if (DatagramBytes > TsRepRouterProtocol::MaxInternalDatagram ||
            DatagramBytes != sizeof(ERouterMsgType) + PayloadBytes ||
			PayloadBytes < 2 * sizeof(uint16))
		{
			return false;
		}

		FValidatedSlaveMessage ValidatedMessage;
		FTsRepReader BodyReader(PayloadReader.GetCurrentData(), PayloadBytes, false);
		BodyReader << ValidatedMessage.DSPort;
		BodyReader << ValidatedMessage.SlavePort;
        if (!TsRepRouterProtocol::ReadCapabilities(BodyReader,ValidatedMessage.Instance) ||
            !TsRepRouterProtocol::ReadEnvelopeSelection(BodyReader,ValidatedMessage.LordInstance)) return false;
        if (RouterMsgType != RouterMsg_SlaveHeartbeat && !ValidatedMessage.LordInstance.IsValid()) return false;
		if (BodyReader.HasReadError() || ValidatedMessage.DSPort == 0 || ValidatedMessage.SlavePort == 0)
		{
			return false;
		}

		bool bIsValid = false;
		switch (RouterMsgType)
		{
		case RouterMsg_SlaveHeartbeat:
			if (BodyReader.GetSizeLeft() != sizeof(uint64) + sizeof(uint16)) return false;
            BodyReader << ValidatedMessage.RegistrationSequence;
            bIsValid = ValidatedMessage.RegistrationSequence != 0;
			break;
		case RouterMsg_SlaveUniversalData:
			bIsValid = ValidateUniversalRecord(BodyReader.GetCurrentData(), BodyReader.GetSizeLeft());
			break;
		case RouterMsg_SlaveUniversalDataBatch:
			bIsValid = ValidateUniversalBatch(BodyReader, DatagramBytes, ValidatedMessage.BatchRecordCount);
			break;
		default:
			return false;
		}

		if (!bIsValid)
		{
			return false;
		}
		OutMessage = ValidatedMessage;
		return true;
	}

	// Reads as much of a reliability report as the payload actually contains. Never reads past the
	// end, so it never trips the reader's out-of-bounds ensure regardless of what a peer sends.
	FORCEINLINE FTsRepClientReliabilityReport ReadClientReliabilityReport(FTsRepReader& Reader)
	{
		FTsRepClientReliabilityReport Report;
		if (Reader.GetSizeLeft() < ReliabilityReportCoreBytes)
		{
			return Report; // bValid stays false: discard.
		}
		Report.bValid = true;
		Reader << Report.GapDelta;
		Reader << Report.LargeGapDelta;
		Reader << Report.OutOfOrderDelta;
		Reader << Report.DeadlockDelta;
		Reader << Report.ExpectedDelta;
		Reader << Report.MissingDelta;

		// All four obj-data fields are written together by the client, so one check covers the group.
		Report.bHasObjDataFields = Reader.GetSizeLeft() >= ReliabilityReportObjDataBytes;
		if (Report.bHasObjDataFields)
		{
			Reader << Report.ObjResolvedDelta;
			Reader << Report.ObjStaleDelta;
			Reader << Report.ObjUnresolvedDelta;
			Reader << Report.ObjMaxWaitMs;
			// The gauge was appended after the complete obj-data group. If only a partial
			// obj-data tail arrived, none of those bytes may be reinterpreted as the gauge.
			Report.bHasLossGauge = Reader.GetSizeLeft() >= ReliabilityReportGaugeBytes;
			if (Report.bHasLossGauge)
			{
				Reader << Report.RealTimeLossPercent;
			}
		}
		return Report;
	}

	// -----------------------------------------------------------------------------------------
	// Lord router dispatch.
	// -----------------------------------------------------------------------------------------
	// The Lord router socket is bound with BoundToPort(TS_REP_ROUTER_PORT) and NO BoundToAddress,
	// so unlike the DS's loopback-bound receive socket it accepts datagrams from ANY internet host.
	// Its kind byte is therefore untrusted input: anything not addressed Slave->Lord or
	// Client->Lord must be dropped, never asserted on. RouterMsg_UniversalTravelFailedAlert
	// previously hit a bare check(0) here, so one spoofable UDP byte could kill a non-Shipping DS.
	enum class ERouterDispatch : uint8
	{
		SlaveMessage,  // Slave -> Lord: route to ProcessSlaveMessage
		ClientMessage, // Client -> Lord: route to ProcessClientMessage
		Drop,          // Lord -> Slave kinds, and unknown kinds: count and drop
	};

	FORCEINLINE ERouterDispatch ClassifyRouterMsgType(const ERouterMsgType RouterMsgType)
	{
		switch (RouterMsgType)
		{
		case RouterMsg_SlaveHeartbeat:
		case RouterMsg_SlaveUniversalData:
		case RouterMsg_SlaveUniversalDataBatch:
			return ERouterDispatch::SlaveMessage;
		case RouterMsg_ClientHeartbeat:
		case RouterMsg_ClientMessage:
			return ERouterDispatch::ClientMessage;
		// Lord -> Slave directions: arriving HERE means the sender is neither a slave nor a client.
		case RouterMsg_SlaveDeadAlert:
		case RouterMsg_UniversalTravelFailedAlert:
		default:
			return ERouterDispatch::Drop;
		}
	}
}
