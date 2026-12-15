// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Copyright Epic Games, Inc. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "TsRepArchive.h"
#include "TsRepEndpoint.h"
#include "TsRepRouterProtocol.h"
#include "TsRepThread.h"
#include "RepUtils.h"
#include "Interfaces/IPv4/IPv4Address.h"

extern bool GIsObjectUniversalReplicationEnabled;

enum EFunctionFlagsEx : uint32
{
	FUNC_NetReliableOwner = 0x00000010, // This value is marked as unuse in the Engine (EFunctionFlags).
};

// Wire marker occupying the first byte of every bunch datagram header (see
// FTsRepWriter_BunchData::SerializePacketHeader / FTsRepReader_BunchData::ExtractPacketHeader).
//
// The uint8 underlying type is load-bearing and part of the network wire format: a valid marker
// is only Full(0) or Divided(1), but the field is read as a full byte so the receiver can detect a
// third, out-of-band state — any value >= 2 means the byte is corrupt (damaged in transit, or a
// Shipping check()-strip that dropped the header so the payload's first byte was misread as the
// marker). Callers MUST treat that corrupt state as "drop the datagram", never as a valid kind,
// because the following bytes cannot be trusted as a bunch header. Do NOT change the underlying
// type or the numeric values — server and client must agree on this byte.
enum class ETsRepPacketKind : uint8
{
	Full    = 0, // A single, complete (non-fragmented) bunch datagram; no divided fields follow.
	Divided = 1, // One fragment of a divided packet; followed by ID / Position / Count fields.
	// Values >= 2 are never written. Encountering one on read means the marker is corrupt.
};

// The two high bits of the marker byte make the S2C header self-describing. HASCRC means a 2-byte
// CRC16 follows the kind-specific fields. HAS_WIRE_SESSION means a uint64 route/session epoch follows
// the marker immediately, before either the CRC or divided-fragment fields. A legacy sender writes
// marker 0/1 with both bits clear, which new receivers continue to parse as the old header layout.
// The kind (Full/Divided) lives in the low six bits; mask both flags before interpreting the kind.
static constexpr uint8 TSREP_PACKET_HASCRC_FLAG          = 0x80;
static constexpr uint8 TSREP_PACKET_HAS_WIRE_SESSION_FLAG = 0x40;
static constexpr uint8 TSREP_PACKET_KIND_MASK            = 0x3F;

// Mirror of the above for the C2S router-message path. The high bit of the RouterMsgType byte
// (the first byte of every client->router datagram) flags whether a 2-byte CRC16 TRAILER is
// appended to the datagram. ERouterMsgType uses values 0..5, so 0x80 is free. The client sets this
// bit + appends the trailer when tsrep.PacketCRC.Validate is on; the Lord Router masks the bit off
// for its own dispatch decision (the forwarded bytes keep the bit, so the slave DS can read it);
// the slave DS reads presence from this bit — never from its own CVar — and verifies the trailer
// when present, so a CRC-on/CRC-off skew between client and DS can never desync the header. An
// un-flagged datagram (old client, or an intra-cluster Lord<->Slave message that is never stamped)
// has no trailer and the server verify is skipped silently. The kind lives in the low bits.
static constexpr uint8 TSREP_ROUTERMSG_HASCRC_FLAG          = 0x80;
static constexpr uint8 TSREP_ROUTERMSG_HAS_WIRE_SESSION_FLAG = 0x40;
static constexpr uint8 TSREP_ROUTERMSG_KIND_MASK             = 0x3F;

// True when a decoded marker is neither Full nor Divided, i.e. the header byte is corrupt and the
// rest of the datagram must not be parsed. Centralizes the ">= 2 is corrupt" contract. Operates on the
// KIND (call after masking off TSREP_PACKET_HASCRC_FLAG and TSREP_PACKET_HAS_WIRE_SESSION_FLAG).
FORCEINLINE bool IsCorruptPacketKind(ETsRepPacketKind PacketKind)
{
	return static_cast<uint8>(PacketKind) > static_cast<uint8>(ETsRepPacketKind::Divided);
}

struct REPMULTITHREADS_API FTsRepWriter_ServerSideData : FTsRepWriter
{
	FTsRepWriter_ServerSideData()
	{
	}
	FTsRepWriter_ServerSideData(const uint16 InDSPort, const FNetworkGUID& InGUID)
	{
		// Protocol v2 always reserves the source-DS field. The CVar controls only the
		// semantic value, never field presence, so client/server CVar skew cannot shift
		// the following compact NetGUID.
		const uint16 WireDSPort = GIsObjectUniversalReplicationEnabled ? InDSPort : 0;
		*this << WireDSPort;
		if (InGUID.ObjectId < TNumericLimits<uint8>::Max() - 1)
		{
			*this << static_cast<uint8>(InGUID.ObjectId);
		}
		else if (InGUID.ObjectId < TNumericLimits<uint16>::Max() - 1)
		{
			*this << static_cast<uint16>(InGUID.ObjectId);
		}
		else
		{
			*this << InGUID;
		}
		ensureAlways(InGUID.ObjectId < 999999999999);
	}
	bool Is1ByteNetGUID()
	{
		return Pos == sizeof(uint16) + sizeof(uint8);
	}
	bool Is2ByteNetGUID()
	{
		return Pos == sizeof(uint16) + sizeof(uint16);
	}
};

struct REPMULTITHREADS_API FTsRepReader_ServerSideData : FTsRepReader
{
	FTsRepReader_ServerSideData(const void* InData, const SIZE_T InSize, const bool bCopyData = true)
		: FTsRepReader(InData, InSize, bCopyData)
	{

	}
	void ExtractData(uint16& OutFromDSPort, FNetworkGUID& OutActorGUID)
	{
		uint16 WireDSPort = 0;
		*this << WireDSPort;
		OutFromDSPort = GIsObjectUniversalReplicationEnabled ? WireDSPort : 0;
		*this << OutActorGUID;
		ensureAlways(OutActorGUID.ObjectId < 999999999999);
	}
	void ExtractData2B(uint16& OutFromDSPort, FNetworkGUID& OutActorGUID)
	{
		uint16 WireDSPort = 0;
		*this << WireDSPort;
		OutFromDSPort = GIsObjectUniversalReplicationEnabled ? WireDSPort : 0;
		uint16 OutActorGUIDObjectId;
		*this << OutActorGUIDObjectId;
		OutActorGUID.ObjectId = OutActorGUIDObjectId;
	}
	void ExtractData1B(uint16& OutFromDSPort, FNetworkGUID& OutActorGUID)
	{
		uint16 WireDSPort = 0;
		*this << WireDSPort;
		OutFromDSPort = GIsObjectUniversalReplicationEnabled ? WireDSPort : 0;
		uint8 OutActorGUIDObjectId;
		*this << OutActorGUIDObjectId;
		OutActorGUID.ObjectId = OutActorGUIDObjectId;
	}
};

struct REPMULTITHREADS_API FTsRepWriter_BunchData : FTsRepWriter
{
	// Full (non-fragmented) header: [marker=Full|HAS_WIRE_SESSION(|HASCRC)] [WireSessionId]
	// [FullPacketCRC16 if bWriteCRC]. FullPacketCRC16
	// is the CRC16 of the payload that follows (the merged bunch buffer). When bWriteCRC is true the marker
	// gets the TSREP_PACKET_HASCRC_FLAG bit set and the 2 CRC bytes follow; when false the field is OMITTED
	// entirely (saving 2 bytes/datagram) and the bit is clear. The wire stays self-describing — the receiver
	// learns presence from the flag bit, not from its own CVar — so a sender with CRC off and a receiver with
	// CRC on (or vice versa) never disagree on the header size. Keep symmetric with
	// FTsRepReader_BunchData::ExtractPacketHeader and FTsRepUtils::DescribeDatagram.
	void SerializePacketHeader(
		const uint64 WireSessionId,
		const uint16 FullPacketCRC16,
		const bool bWriteCRC)
	{
		uint8 Marker = static_cast<uint8>(ETsRepPacketKind::Full) |
			TSREP_PACKET_HAS_WIRE_SESSION_FLAG;
		if (bWriteCRC)
		{
			Marker |= TSREP_PACKET_HASCRC_FLAG;
		}
		*this << Marker;
		*this << WireSessionId;
		if (bWriteCRC)
		{
			*this << FullPacketCRC16;
		}
	}

	// Legacy header writer retained for replay/compatibility paths that intentionally have no live session.
	void SerializePacketHeader(const uint16 FullPacketCRC16, const bool bWriteCRC)
	{
		uint8 Marker = static_cast<uint8>(ETsRepPacketKind::Full);
		if (bWriteCRC)
		{
			Marker |= TSREP_PACKET_HASCRC_FLAG;
		}
		*this << Marker;
		if (bWriteCRC)
		{
			*this << FullPacketCRC16;
		}
	}
	// Divided-fragment header. FullPacketCRC16 is a whole-message integrity checksum: it is the CRC16 of
	// the ENTIRE pre-division buffer (all fragments' payloads concatenated), computed once by the sender
	// and stamped identically into every fragment. The receiver recomputes it over the reassembled buffer
	// and compares — a single field that simultaneously proves all fragments arrived, in order, untruncated
	// and uncorrupted. When bWriteCRC is true the marker gets TSREP_PACKET_HASCRC_FLAG set and the 2 CRC
	// bytes follow the Count field; when false they are OMITTED and the bit is clear. Presence is carried by
	// the flag bit (self-describing), so a CRC-skew between sender and receiver never desyncs the header.
	// Keep symmetric with FTsRepReader_BunchData::ExtractPacketHeader and FTsRepUtils::DescribeDatagram.
	int32 SerializePacketHeader(
		const ETsRepPacketKind PacketKind,
		const uint64 WireSessionId,
		const uint16 DividedPacketsID,
		const uint8 DividedPacketsPosition,
		const uint8 DividedPacketsCount,
		const uint16 FullPacketCRC16,
		const bool bWriteCRC)
	{
		SIZE_T SizeBefore = GetDataSize();
		uint8 Marker = static_cast<uint8>(PacketKind) |
			TSREP_PACKET_HAS_WIRE_SESSION_FLAG;
		if (bWriteCRC)
		{
			Marker |= TSREP_PACKET_HASCRC_FLAG;
		}
		*this << Marker;
		*this << WireSessionId;
		*this << DividedPacketsID;
		*this << DividedPacketsPosition;
		*this << DividedPacketsCount;
		if (bWriteCRC)
		{
			*this << FullPacketCRC16;
		}
		return GetDataSize() - SizeBefore;
	}

	// Legacy header writer retained for replay/compatibility paths that intentionally have no live session.
	int32 SerializePacketHeader(
		const ETsRepPacketKind PacketKind,
		const uint16 DividedPacketsID,
		const uint8 DividedPacketsPosition,
		const uint8 DividedPacketsCount,
		const uint16 FullPacketCRC16,
		const bool bWriteCRC)
	{
		SIZE_T SizeBefore = GetDataSize();
		uint8 Marker = static_cast<uint8>(PacketKind);
		if (bWriteCRC)
		{
			Marker |= TSREP_PACKET_HASCRC_FLAG;
		}
		*this << Marker;
		*this << DividedPacketsID;
		*this << DividedPacketsPosition;
		*this << DividedPacketsCount;
		if (bWriteCRC)
		{
			*this << FullPacketCRC16;
		}
		return GetDataSize() - SizeBefore;
	}
	void SerializeBunchHeader(const EServerRawDataType InType, const uint16 BunchDataSize, const uint64 ToPlayerUniqueId, uint16& OutPacketId);

// Resend path: use the fixed PacketID; do not generate a new ID.
	void SerializeBunchHeader(const EServerRawDataType InType, const uint16 BunchDataSize, uint16 FixedPacketId);

	void SerializeBunchHeader(const EServerRawDataType InType, const uint16 BunchDataSize);
};

// Byte size of the router route envelope that precedes a forwarded client datagram:
// capabilities, selected envelope/Lord boot, address family, port, scope, then address bytes. The client's own
// datagram (RouterMsgType first) begins immediately after this, so any offset arithmetic over a
// forwarded packet must use this constant rather than a hard-coded header length.
static constexpr SIZE_T RouterEndpointEnvelopeBytes =
    TsRepRouterProtocol::CapabilityBytes + TsRepRouterProtocol::EnvelopeSelectionBytes + TsRepRouterProtocol::EndpointBytes;

struct REPMULTITHREADS_API FTsRepWriter_RouterData : FTsRepWriter
{
    FTsRepWriter_RouterData(const FTsRepEndpointKey& Endpoint, const FGuid& Instance, const FGuid& LordInstance)
    {
        TsRepRouterProtocol::WriteCapabilities(*this,Instance);
        TsRepRouterProtocol::WriteEnvelopeSelection(*this,LordInstance);
        TsRepRouterProtocol::WriteEndpoint(*this,Endpoint);
    }
    FTsRepWriter_RouterData(ERouterMsgType Kind, const FGuid& Instance, const FGuid& LordInstance)
        : FTsRepWriter_RouterData(FTsRepEndpointKey(),Instance,LordInstance) { *this << Kind; }
};

struct REPMULTITHREADS_API FTsRepReader_RouterData : FTsRepReader
{
    FGuid Instance;
    FGuid LordInstance;
    FTsRepReader_RouterData(const void* Data, SIZE_T Size) : FTsRepReader(Data,Size,false) {}
    bool ExtractData(FTsRepEndpointKey& Endpoint, ERouterMsgType& Kind)
    {
        Kind=static_cast<ERouterMsgType>(0xff); Endpoint={};
        if (GetSizeLeft()<RouterEndpointEnvelopeBytes+1)
        {
            // Preserve the archive's error flag for truncation callers.
            Jump(RouterEndpointEnvelopeBytes+1);
            return false;
        }
        if (!TsRepRouterProtocol::ReadCapabilities(*this,Instance) ||
            !TsRepRouterProtocol::ReadEnvelopeSelection(*this,LordInstance) || !LordInstance.IsValid() ||
            !TsRepRouterProtocol::ReadEndpoint(*this,Endpoint,true)) return false;
        *this << Kind;
        return !HasReadError();
    }
};

struct REPMULTITHREADS_API FTsRepReader_BunchData : FTsRepReader
{
	FTsRepReader_BunchData(const void* InData, const SIZE_T InSize, const bool bCopyData = true)
		: FTsRepReader(InData, InSize, bCopyData)
	{

	}
	// OutFullPacketCRC16 receives the whole-message checksum carried in the header; OutbHasCRC reports
	// whether the sender actually included it (the TSREP_PACKET_HASCRC_FLAG bit in the marker). When
	// OutbHasCRC is false the CRC bytes were omitted from the wire, OutFullPacketCRC16 is 0, and the caller
	// MUST skip verification. See FTsRepWriter_BunchData::SerializePacketHeader for the field's meaning.
	void ExtractPacketHeader(
		ETsRepPacketKind& PacketKind,
		uint64& OutWireSessionId,
		bool& OutbHasWireSession,
		uint16& DividedPacketsID,
		uint8& DividedPacketsPosition,
		uint8& DividedPacketsCount,
		uint16& OutFullPacketCRC16,
		bool& OutbHasCRC)
	{
		OutWireSessionId = 0;
		OutbHasWireSession = false;
		OutFullPacketCRC16 = 0;
		OutbHasCRC = false;
		uint8 Marker = 0;
		*this << Marker;
		// Read optional-field presence from the wire, never from local state. The session, when present,
		// is always the first field after the marker and therefore precedes both header layouts.
		OutbHasCRC = (Marker & TSREP_PACKET_HASCRC_FLAG) != 0;
		OutbHasWireSession = (Marker & TSREP_PACKET_HAS_WIRE_SESSION_FLAG) != 0;
		PacketKind = static_cast<ETsRepPacketKind>(Marker & TSREP_PACKET_KIND_MASK);
		// `check` compiles out in Shipping, leaving a corrupt marker (kind >= 2) to fall through
		// and read the divided ID/Position/Count bytes as garbage. Use EnsureMsgf so the
		// dev-mode assertion survives, and on corruption leave PacketKind carrying the
		// bad value (so the caller can drop the datagram) without advancing Pos into the
		// meaningless divided fields.
		if (!EnsureMsgf(!IsCorruptPacketKind(PacketKind),
			TEXT("FTsRepReader_BunchData: corrupt packet kind marker %u (expected Full=0 or Divided=1)"),
			static_cast<uint8>(PacketKind)))
		{
			DividedPacketsID = 0;
			DividedPacketsPosition = 0;
			DividedPacketsCount = 0;
			OutbHasWireSession = false;
			OutbHasCRC = false;
			return;
		}
		if (OutbHasWireSession)
		{
			*this << OutWireSessionId;
		}
		if (PacketKind == ETsRepPacketKind::Divided)
		{
			*this << DividedPacketsID;
			*this << DividedPacketsPosition;
			*this << DividedPacketsCount;
			if (OutbHasCRC)
			{
				*this << OutFullPacketCRC16;
			}
		}
		else // ETsRepPacketKind::Full
		{
			// Full header carries the CRC16 (if present) after the optional wire session (no divided fields). Once
			// consumed, Pos points at the payload, so GetSizeLeft() at the caller is exactly the
			// checksummed payload size.
			if (OutbHasCRC)
			{
				*this << OutFullPacketCRC16;
			}
		}
	}

	// Legacy reader retained for existing callers. It still consumes a session-bearing header correctly,
	// but deliberately discards the decoded session; live receive paths must use the overload above.
	void ExtractPacketHeader(
		ETsRepPacketKind& PacketKind,
		uint16& DividedPacketsID,
		uint8& DividedPacketsPosition,
		uint8& DividedPacketsCount,
		uint16& OutFullPacketCRC16,
		bool& OutbHasCRC)
	{
		uint64 IgnoredWireSessionId = 0;
		bool bIgnoredHasWireSession = false;
		ExtractPacketHeader(
			PacketKind,
			IgnoredWireSessionId,
			bIgnoredHasWireSession,
			DividedPacketsID,
			DividedPacketsPosition,
			DividedPacketsCount,
			OutFullPacketCRC16,
			OutbHasCRC);
	}
	void ExtractBunchHeader(EServerRawDataType& InType, uint16& BunchDataSize, uint16& BunchPacketId)
	{
		*this << InType;
		*this << BunchDataSize;
		if (FTsRepUtils::IsReliableType(InType))
		{
			// Only Reliable Data Should Contain PacketId.
			*this << BunchPacketId;
		}
		else
		{
			BunchPacketId = 0;
		}
	}
};

struct REPMULTITHREADS_API FTsRepWriter_RPC : FTsRepWriter
{
	explicit FTsRepWriter_RPC() = default;
	FTsRepWriter_RPC(const EServerRawDataType InType, FNetworkGUID InGUID, uint16 InMsgId)
	{
		// No type byte written — caller encodes direction+tier+reliability in the bunch header.
		if (FServerRawDataTypeHelper_IsObjBoundRPC(InType))
		{
			if (FServerRawDataTypeHelper_IsRPC1B(InType))
			{
				*this << static_cast<uint8>(InGUID.ObjectId);
			}
			else if (FServerRawDataTypeHelper_IsRPC2B(InType))
			{
				*this << static_cast<uint16>(InGUID.ObjectId);
			}
			else
			{
				*this << InGUID;
			}
		}
		*this << InMsgId;
		// MsgId semantics depend on the RPC tier:
		// - Obj-bound RPC: a 0-based per-class layout index (FTsRepUtils::GetRPCFunctionIndex), so 0
		//   is legitimate — it identifies the alphabetically-first net RPC of the bound object (e.g.
		//   AStatObjActor's ClientDDosSim). The receive side resolves it via GetRPCFunctionByIndex,
		//   which is 0-based and symmetric. Asserting InMsgId > 0 here crashes DebugGame on a valid
		//   index-0 obj-bound RPC. The not-found/invalid case is already rejected upstream by
		//   check(bFound) at the index-resolution site (TsRep.cpp).
		// - Player-specific RPC: a global DSMsgConst where 0 == Msg_None == invalid/unset. Keep the
		//   dev guard on this tier so callers that pass an unset msgId are caught in
		//   DebugGame (Shipping strips check(), so this never affected the wire format).
		if (!FServerRawDataTypeHelper_IsObjBoundRPC(InType))
		{
			checkf(InMsgId > 0, TEXT("Player-specific RPC requires a valid DSMsgConst (>0); got 0 (Msg_None?)"));
		}
	}

	template<typename T>
	FTsRepWriter_RPC& operator<<(const TArray<T>& Value)
	{
		FScriptArray* ScriptArray = new FScriptArray();
		const int32 ElementSize = sizeof(T);
		const int32 ArrayNum = Value.Num();
		ScriptArray->Empty(0, ElementSize, 8);
		ScriptArray->AddZeroed(Value.Num(), sizeof(T), 8);
		// Use memcpy for POD types, otherwise copy construct
		if (TIsPODType<T>::Value)
		{
			FMemory::Memcpy(ScriptArray->GetData(), Value.GetData(), ArrayNum * ElementSize);
		}
		else
		{
			T* Dest = static_cast<T*>(ScriptArray->GetData());
			for (int32 i = 0; i < ArrayNum; ++i)
			{
				new (Dest + i) T(Value[i]);
			}
		}
		CopyFrom(ScriptArray, sizeof(FScriptArray));
		TempScriptArray.Add(MakeShareable(ScriptArray));
		return *this;
	}

	template<typename T>
	FTsRepWriter_RPC& operator<<(T&& Value)
	{
		using DecayedType = typename std::decay<T>::type;
		// The RPC path needs a byte-exact native Parms frame: Exec hands this buffer to
		// SerializeRPCProperties, which reads each param at its native UFunction offset. The base
		// FTsRepWriter encodes FString / TCHAR* as a length-prefixed wire blob (wrong layout here),
		// so place a native FString object instead — regardless of const/ref-ness of the argument.
		// SerializeRPCProperties' FStrProperty branch does the wire encoding later, symmetric with the
		// reader (FTsRepRPCArchive::LocalObjectExec's FStrProperty branch).
		if constexpr (std::is_same_v<DecayedType, FString>)
		{
			PlaceNative(static_cast<const FString&>(Value));
		}
		else if constexpr (std::is_same_v<DecayedType, const TCHAR*> || std::is_same_v<DecayedType, TCHAR*>)
		{
			PlaceNative(FString(Value));
		}
		else
		{
			FTsRepWriter::operator<<(Value);
		}
		return *this;
	}
};

struct REPMULTITHREADS_API FTsRepReader_RPC : FTsRepReader
{
	FTsRepReader_RPC(const void* InData, const SIZE_T InSize) : FTsRepReader(InData, InSize)
	{

	}
	void ExtractHeader(FNetworkGUID& OutObjGUID, uint16& OutMsgId, const EServerRawDataType InKnownType)
	{
		// Type byte no longer in payload — caller passes InKnownType from the bunch header.
		if (FServerRawDataTypeHelper_IsObjBoundRPC(InKnownType))
		{
			if (FServerRawDataTypeHelper_IsRPC1B(InKnownType))
			{
				uint8 CompactId = 0;
				*this << CompactId;
				OutObjGUID.ObjectId = CompactId;
			}
			else if (FServerRawDataTypeHelper_IsRPC2B(InKnownType))
			{
				uint16 CompactId = 0;
				*this << CompactId;
				OutObjGUID.ObjectId = CompactId;
			}
			else
			{
				*this << OutObjGUID;
			}
		}
		*this << OutMsgId;
		// See FTsRepWriter_RPC: 0 is a valid 0-based layout index for obj-bound RPCs (the first-sorted
		// net RPC of the bound object), but means Msg_None (invalid/unset) for player-specific RPCs.
		// Only soft-warn on the player-specific tier; obj-bound index 0 must be accepted silently.
		if (!FServerRawDataTypeHelper_IsObjBoundRPC(InKnownType))
		{
			ensureMsgf(OutMsgId > 0, TEXT("Player-specific RPC got invalid MsgId 0 (Msg_None). type=%d guid=%s"), (int32)InKnownType, *OutObjGUID.ToString());
		}
	}
};

// DS -> DS (router) NetGUID mapping. ObjName here is the archetype package path and is functional:
// the peer DS forwards it to its clients, which spawn the actor from it. Changing this layout is a
// breaking network change (DS + slave DS + router must ship together).
struct REPMULTITHREADS_API FTsRepWriter_Universal_ObjNetGUID : FTsRepWriter
{
	explicit FTsRepWriter_Universal_ObjNetGUID() = default;
	FTsRepWriter_Universal_ObjNetGUID(
		const FString& InObjName,
		const FNetworkGUID& InOuterNetGUID,
		const FVector& InObjLocation,
		const FString& InOuterObjName,
		const bool& bInHasOuterNetGUID,
		const FRotator& InObjRotation,
		const FNetworkGUID& InOuterOuterNetGUID)
	{
		*this << InObjName;
		*this << InOuterNetGUID;
		*this << InObjLocation;
		*this << InObjRotation;
		*this << bInHasOuterNetGUID;
		if (bInHasOuterNetGUID)
		{
			*this << InOuterObjName;
			*this << InOuterOuterNetGUID;
		}
	}
};

struct REPMULTITHREADS_API FTsRepReader_Universal_ObjNetGUID : FTsRepReader
{
	FTsRepReader_Universal_ObjNetGUID(const void* InData, const SIZE_T InSize) : FTsRepReader(InData, InSize)
	{

	}
	// Must stay in lockstep with FTsRepWriter_Universal_ObjNetGUID above.
	void ExtractHeader(FString& OutObjName,
		FNetworkGUID& OutOuterNetGUID,
		FVector& OutObjLocation,
		FString& OutOuterObjName,
		FRotator& OutObjRotation,
		FNetworkGUID& OutOuterOuterNetGUID)
	{
		*this << OutObjName;
		*this << OutOuterNetGUID;
		*this << OutObjLocation;
		*this << OutObjRotation;
		bool bHasOuterNetGUID;
		*this << bHasOuterNetGUID;
		if (bHasOuterNetGUID)
		{
			*this << OutOuterObjName;
			*this << OutOuterOuterNetGUID;
		}
	}
};
