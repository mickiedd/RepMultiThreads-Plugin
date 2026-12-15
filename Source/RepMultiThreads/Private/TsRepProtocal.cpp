// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepProtocal.h"
#include "TsRep.h"

void FTsRepWriter_BunchData::SerializeBunchHeader(const EServerRawDataType InType, const uint16 BunchDataSize, const uint64 ToPlayerUniqueId, uint16& OutPacketId)
{
	*this << InType;
	*this << BunchDataSize;
	if (FTsRepUtils::IsReliableType(InType))
	{
		// Only Reliable Data Should Contain PacketId.
		// Also, Divided Packet do not need to generate PacketId.
		// Generate a PacketId for this Bunch.
		OutPacketId = FTsRep::Instance().GeneratePacketId(ToPlayerUniqueId);
		*this << OutPacketId;
	}
	else
	{
		OutPacketId = 0;
	}
}

void FTsRepWriter_BunchData::SerializeBunchHeader(const EServerRawDataType InType, const uint16 BunchDataSize, uint16 FixedPacketId)
{
// Resend path: write the original PacketID directly; do not generate a new ID.
	*this << InType;
	*this << BunchDataSize;
	if (FTsRepUtils::IsReliableType(InType))
	{
		*this << FixedPacketId;
	}
}

void FTsRepWriter_BunchData::SerializeBunchHeader(const EServerRawDataType InType, const uint16 BunchDataSize)
{
	*this << InType;
	*this << BunchDataSize;
	if (FTsRepUtils::IsReliableType(InType))
	{
		uint16 ZeroNum = 0;
		*this << ZeroNum;
	}
}
