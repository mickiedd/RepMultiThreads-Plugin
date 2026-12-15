// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "TsRepWireCompat.h"
#include "TsRepReliableRpcTracker.h"

// These are the production serializers. Keep identity in the shared prefix so new uplink
// message kinds cannot accidentally serialize their first payload field as a PlayerId.
namespace TsRepClientWire
{
	// Evaluate after optional CRC finalization; includes the complete uint32 receipt field.
	inline bool FitsPublicDatagram(SIZE_T SerializedBytes, SIZE_T LocalBufferLimit)
	{
		return SerializedBytes > 0 && SerializedBytes <= FMath::Min<SIZE_T>(LocalBufferLimit, TsRepRouterProtocol::MaxPublicDatagram);
	}

	struct FHeader
	{
		uint16 DSPort = 0;
		uint16 ConnectionPort = 0;
		uint64 PlayerId = 0;
		uint64 WireSessionId = 0;
		uint8 Watermark = 0;
	};

	inline bool WriteMessagePrefix(FTsRepWriter& Writer, const FHeader& Header, EClientSendMessageType Type)
	{
		if (!Header.DSPort || !Header.ConnectionPort || !Header.PlayerId ||
			((Type == Msg_Port) != (Header.WireSessionId == 0))) return false;
		const uint8 RouterKind = static_cast<uint8>(RouterMsg_ClientMessage) |
			(Header.WireSessionId ? TSREP_ROUTERMSG_HAS_WIRE_SESSION_FLAG : 0);
		Writer << RouterKind;
		if (Header.WireSessionId) Writer << Header.WireSessionId;
		Writer << Header.DSPort;
		Writer << Header.Watermark;
		Writer << Type;
		Writer << Header.ConnectionPort;
		Writer << Header.PlayerId;
		return true;
	}

	inline bool WriteControl(FTsRepWriter& Writer, const FHeader& Header, EClientSendMessageType Type,
		int32 Code, FNetworkGUID NetGUID, FGuid Challenge, uint64 RequestNonce, FGuid BootstrapSecret)
	{
		if ((Type == Msg_Port && (!RequestNonce || !BootstrapSecret.IsValid() || Code < 0)) ||
			(Type == Msg_HandShake && (!Challenge.IsValid() || !RequestNonce))) return false;
		if (!WriteMessagePrefix(Writer, Header, Type)) return false;
		if (Code >= 0) { const uint16 WireCode = static_cast<uint16>(Code); Writer << WireCode; }
		if (NetGUID.IsValid()) Writer << NetGUID;
		if (Type == Msg_HandShake) Writer << Challenge;
		else if (Type == Msg_Port)
		{
			Writer << RequestNonce;
			Writer << BootstrapSecret;
			Writer << TsRepWireCompat::TsRepProtocolVersion;
			Writer << TsRepWireCompat::TsRepAdvertisedFeatureBits;
		}
		return true;
	}

	inline bool WriteObjResyncRequest(FTsRepWriter& Writer, const FHeader& Header, uint32 RequestId)
	{
		if (!RequestId || !WriteMessagePrefix(Writer, Header, Msg_ObjResyncRequest)) return false;
		Writer << RequestId;
		return true;
	}

	inline bool WriteRPC(FTsRepWriter& Writer, const FHeader& Header, EClientSendMessageType Type,
		FNetworkGUID NetGUID, uint16 MessageId, ETsRPCReliability Reliability, REL_RPCID_TYPE ReliableId,
		const TArray<uint8>& Payload)
	{
		if ((Type != Msg_ServerRPC && Type != Msg_ObjServerRPC) ||
			!WriteMessagePrefix(Writer, Header, Type)) return false;
		Writer << NetGUID;
		Writer << MessageId;
		Writer << Reliability;
		if (Reliability != ETsRPCReliability::Unreliable) Writer << ReliableId;
		Writer.CopyFrom(Payload.GetData(), Payload.Num());
		return true;
	}

	inline bool WriteReliabilityReport(FTsRepWriter& Writer, const FHeader& Header,
		const FTsRepClientReliabilityReport& Report)
	{
		if (!WriteMessagePrefix(Writer, Header, Msg_ClientReliabilityReport)) return false;
		Writer << Report.GapDelta; Writer << Report.LargeGapDelta;
		Writer << Report.OutOfOrderDelta; Writer << Report.DeadlockDelta;
		Writer << Report.ExpectedDelta; Writer << Report.MissingDelta;
		Writer << Report.ObjResolvedDelta; Writer << Report.ObjStaleDelta;
		Writer << Report.ObjUnresolvedDelta; Writer << Report.ObjMaxWaitMs;
		Writer << Report.RealTimeLossPercent;
		return true;
	}

	inline bool WriteHeartbeat(FTsRepWriter& Writer, const FHeader& Header)
	{
		if (!Header.DSPort || !Header.ConnectionPort || !Header.PlayerId || !Header.WireSessionId) return false;
		const uint8 Kind = static_cast<uint8>(RouterMsg_ClientHeartbeat) | TSREP_ROUTERMSG_HAS_WIRE_SESSION_FLAG;
		Writer << Kind; Writer << Header.WireSessionId;
		Writer << Header.DSPort; Writer << Header.ConnectionPort; Writer << Header.PlayerId;
		return true;
	}

	inline bool WriteBootstrap(FTsRepWriter& Writer, uint64 PlayerId, FGuid Secret, uint16 RouterPort = 9527)
	{
		if (!PlayerId || !Secret.IsValid() || !RouterPort) return false;
		const bool bAdvertisePort = RouterPort != 9527;
		Writer << TsRepWireCompat::EndpointBootstrapMagic;
		Writer << (bAdvertisePort ? TsRepWireCompat::EndpointBootstrapRouterPortVersion : TsRepWireCompat::EndpointBootstrapVersion);
		Writer << PlayerId; Writer << Secret;
		Writer << TsRepWireCompat::TsRepProtocolVersion;
		Writer << (TsRepWireCompat::TsRepAdvertisedFeatureBits |
			(bAdvertisePort ? TsRepWireCompat::TsRepFeature_RouterPortAdvertised : 0));
		if (bAdvertisePort) Writer << RouterPort;
		return true;
	}
}
