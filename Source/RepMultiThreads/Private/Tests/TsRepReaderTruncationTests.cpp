// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Automation tests for the truncated-buffer read guard (FTsRepReader::HasReadError).
// Console shortcut: Automation RunTests RepMultiThreads.ReaderTruncation
//
// Locked-down regressions:
//   PacketHeader.Truncated*   A datagram shorter than the marker/divided/CRC header zero-fills the
//                             fields, which decodes as a harmless-looking Full packet with no CRC.
//                             ClientReceivePacketData's drop gate checks HasReadError() in addition
//                             to IsCorruptPacketKind(); without it the truncated datagram was parsed
//                             as a "clean" empty envelope, silently resetting the corrupt-marker
//                             watchdog (2026-08-03).
//   BunchHeader.Truncated*    A final bunch whose header is shorter than type+size(+packetId) reads
//                             BunchDataSize as 0 with Pos clamped to the end, so the loop's "0 <= 0"
//                             size check passes and GetSizeLeft()/IsValid() look identical to a clean,
//                             fully-consumed parse. HasReadError() is the only way the bunch loop can
//                             distinguish the two (2026-08-03).

#include "Misc/AutomationTest.h"
#include "TsRepProtocal.h"
#include "TsRepThread.h"

#if WITH_DEV_AUTOMATION_TESTS

namespace
{
	// Marker byte for a packet kind, with the optional CRC flag — mirrors
	// FTsRepWriter_BunchData::SerializePacketHeader.
	uint8 MakeMarker(const ETsRepPacketKind InKind, const bool bHasCRC)
	{
		return static_cast<uint8>(InKind) | (bHasCRC ? TSREP_PACKET_HASCRC_FLAG : 0);
	}
}

// -- Reader fail-closed state ---------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_ScalarCascade,
	"RepMultiThreads.ReaderTruncation.FailClosed.ScalarCascade",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_ScalarCascade::RunTest(const FString&)
{
	const uint8 OneByte[] = { 0x7F };
	FTsRepReader Reader(OneByte, sizeof(OneByte), false);

	uint16 FirstValue = MAX_uint16;
	Reader << FirstValue;
	TestEqual(TEXT("The first malformed scalar is defaulted"), FirstValue, static_cast<uint16>(0));
	TestTrue(TEXT("The first malformed scalar makes the error sticky"), Reader.HasReadError());
	TestEqual(TEXT("The first malformed read is counted exactly once"),
		Reader.GetFirstReadErrorCountForTest(), static_cast<uint32>(1));
	TestEqual(TEXT("The first failure is not a suppressed cascade"),
		Reader.GetSuppressedReadCascadeCountForTest(), static_cast<uint32>(0));
	TestEqual(TEXT("The first failure clamps Pos to Size"), Reader.GetPositionForTest(), static_cast<int32>(sizeof(OneByte)));

	uint32 CascadedScalar = MAX_uint32;
	Reader << CascadedScalar;
	FString CascadedString(TEXT("must be cleared"));
	Reader << CascadedString;

	TestEqual(TEXT("A cascaded scalar is defaulted without reading"), CascadedScalar, static_cast<uint32>(0));
	TestTrue(TEXT("A cascaded string is emptied without reading"), CascadedString.IsEmpty());
	TestEqual(TEXT("The original malformed-reader count remains one"),
		Reader.GetFirstReadErrorCountForTest(), static_cast<uint32>(1));
	TestEqual(TEXT("Both later read requests are counted as suppressed cascades"),
		Reader.GetSuppressedReadCascadeCountForTest(), static_cast<uint32>(2));
	TestEqual(TEXT("Suppressed reads leave Pos clamped at Size"), Reader.GetPositionForTest(), static_cast<int32>(sizeof(OneByte)));
	TestEqual(TEXT("Suppressed reads leave no bytes"), static_cast<int64>(Reader.GetSizeLeft()), static_cast<int64>(0));
	TestTrue(TEXT("The established exhausted-reader IsValid contract is preserved"), Reader.IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_ArrayCascade,
	"RepMultiThreads.ReaderTruncation.FailClosed.ArrayCascade",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_ArrayCascade::RunTest(const FString&)
{
	// Count=3 followed by only one uint32 element. The second element must cause
	// the one sticky error, and the successfully decoded prefix must not escape.
	const uint8 TruncatedArray[] = {
		0x03, 0x00,
		0x2A, 0x00, 0x00, 0x00,
	};
	FTsRepReader Reader(TruncatedArray, sizeof(TruncatedArray), false);
	TArray<uint32> Values;
	Reader << Values;

	TestTrue(TEXT("A truncated array sets the sticky error"), Reader.HasReadError());
	TestEqual(TEXT("A truncated array is failed closed instead of exposing a prefix"), Values.Num(), 0);
	TestEqual(TEXT("The array produces exactly one first-error event"),
		Reader.GetFirstReadErrorCountForTest(), static_cast<uint32>(1));
	TestEqual(TEXT("The container stops before internally cascading"),
		Reader.GetSuppressedReadCascadeCountForTest(), static_cast<uint32>(0));
	TestEqual(TEXT("The array failure clamps Pos exactly to Size"),
		Reader.GetPositionForTest(), static_cast<int32>(sizeof(TruncatedArray)));

	TArray<uint16> CascadedArray;
	CascadedArray.Add(99);
	Reader << CascadedArray;
	TestEqual(TEXT("A later array is cleared without touching the buffer"), CascadedArray.Num(), 0);
	TestEqual(TEXT("The later array contributes one suppressed cascade"),
		Reader.GetSuppressedReadCascadeCountForTest(), static_cast<uint32>(1));
	TestEqual(TEXT("The first-error count remains one after the cascade"),
		Reader.GetFirstReadErrorCountForTest(), static_cast<uint32>(1));
	TestEqual(TEXT("The cascaded array leaves Pos unchanged"),
		Reader.GetPositionForTest(), static_cast<int32>(sizeof(TruncatedArray)));
	TestTrue(TEXT("The failed array remains exhausted but IsValid"), Reader.IsValid());
	return true;
}

// -- Packet header (datagram-level) ---------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_PacketHeader_ValidFull,
	"RepMultiThreads.ReaderTruncation.PacketHeader.ValidFull",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_PacketHeader_ValidFull::RunTest(const FString&)
{
	const uint8 ValidFull[] = { MakeMarker(ETsRepPacketKind::Full, false) };
	FTsRepReader_BunchData Reader(ValidFull, sizeof(ValidFull));

	ETsRepPacketKind PacketKind;
	uint16 DividedID, FullCRC;
	uint8 Position, Count;
	bool bHasCRC;
	Reader.ExtractPacketHeader(PacketKind, DividedID, Position, Count, FullCRC, bHasCRC);

	TestTrue(TEXT("Full kind decoded"), PacketKind == ETsRepPacketKind::Full);
	TestFalse(TEXT("No CRC claimed"), bHasCRC);
	TestFalse(TEXT("No read error on a well-formed header"), Reader.HasReadError());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_PacketHeader_ValidFullWithCRC,
	"RepMultiThreads.ReaderTruncation.PacketHeader.ValidFullWithCRC",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_PacketHeader_ValidFullWithCRC::RunTest(const FString&)
{
	const uint8 ValidFullCRC[] = { MakeMarker(ETsRepPacketKind::Full, true), 0xCD, 0xAB };
	FTsRepReader_BunchData Reader(ValidFullCRC, sizeof(ValidFullCRC));

	ETsRepPacketKind PacketKind;
	uint16 DividedID, FullCRC;
	uint8 Position, Count;
	bool bHasCRC;
	Reader.ExtractPacketHeader(PacketKind, DividedID, Position, Count, FullCRC, bHasCRC);

	TestTrue(TEXT("Full kind decoded"), PacketKind == ETsRepPacketKind::Full);
	TestTrue(TEXT("CRC presence flag read from the marker"), bHasCRC);
	TestEqual(TEXT("CRC bytes read"), FullCRC, static_cast<uint16>(0xABCD));
	TestFalse(TEXT("No read error on a well-formed header"), Reader.HasReadError());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_PacketHeader_TruncatedEmpty,
	"RepMultiThreads.ReaderTruncation.PacketHeader.TruncatedEmpty",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_PacketHeader_TruncatedEmpty::RunTest(const FString&)
{
	// A zero-length datagram is the worst case: the marker byte itself is truncated.
	const uint8 Empty[1] = { 0 };
	FTsRepReader_BunchData Reader(Empty, 0);

	ETsRepPacketKind PacketKind;
	uint16 DividedID, FullCRC;
	uint8 Position, Count;
	bool bHasCRC;
	Reader.ExtractPacketHeader(PacketKind, DividedID, Position, Count, FullCRC, bHasCRC);

	// The zero-filled marker decodes as a *valid-looking* Full packet with no CRC...
	TestTrue(TEXT("Zeroed marker decodes as Full (not corrupt)"), PacketKind == ETsRepPacketKind::Full);
	TestFalse(TEXT("No CRC claimed"), bHasCRC);
	TestFalse(TEXT("...which the corrupt-marker check alone would accept"), IsCorruptPacketKind(PacketKind));
	// ...and GetSizeLeft()/IsValid() look identical to a clean, fully-consumed parse...
	TestEqual(TEXT("Reader reads as exhausted"), static_cast<int64>(Reader.GetSizeLeft()), static_cast<int64>(0));
	TestTrue(TEXT("...while IsValid() still reports valid"), Reader.IsValid());
	// ...so HasReadError() is the only signal the receive path can rely on.
	TestTrue(TEXT("Truncated header is flagged as a read error"), Reader.HasReadError());
	TestEqual(TEXT("The empty header records one first error"),
		Reader.GetFirstReadErrorCountForTest(), static_cast<uint32>(1));
	TestEqual(TEXT("The empty full-header path has no cascaded fields"),
		Reader.GetSuppressedReadCascadeCountForTest(), static_cast<uint32>(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_PacketHeader_TruncatedDivided,
	"RepMultiThreads.ReaderTruncation.PacketHeader.TruncatedDivided",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_PacketHeader_TruncatedDivided::RunTest(const FString&)
{
	// Divided marker present but the ID/Position/Count fields are missing entirely.
	const uint8 TruncatedDivided[] = { MakeMarker(ETsRepPacketKind::Divided, false) };
	FTsRepReader_BunchData Reader(TruncatedDivided, sizeof(TruncatedDivided));

	ETsRepPacketKind PacketKind;
	uint16 DividedID, FullCRC;
	uint8 Position, Count;
	bool bHasCRC;
	Reader.ExtractPacketHeader(PacketKind, DividedID, Position, Count, FullCRC, bHasCRC);

	TestTrue(TEXT("Divided kind decoded"), PacketKind == ETsRepPacketKind::Divided);
	TestEqual(TEXT("Missing ID zero-filled"), DividedID, static_cast<uint16>(0));
	TestEqual(TEXT("Missing position zero-filled"), Position, static_cast<uint8>(0));
	TestEqual(TEXT("Missing count zero-filled"), Count, static_cast<uint8>(0));
	TestTrue(TEXT("Truncated divided header is flagged as a read error"), Reader.HasReadError());
	TestEqual(TEXT("Only the missing ID transitions the reader into error"),
		Reader.GetFirstReadErrorCountForTest(), static_cast<uint32>(1));
	TestEqual(TEXT("Missing position and count are suppressed cascades"),
		Reader.GetSuppressedReadCascadeCountForTest(), static_cast<uint32>(2));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_PacketHeader_ValidDivided,
	"RepMultiThreads.ReaderTruncation.PacketHeader.ValidDivided",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_PacketHeader_ValidDivided::RunTest(const FString&)
{
	// Divided marker + ID=0x1234, Position=2, Count=3.
	const uint8 ValidDivided[] = {
		MakeMarker(ETsRepPacketKind::Divided, false),
		0x34, 0x12,
		0x02,
		0x03,
	};
	FTsRepReader_BunchData Reader(ValidDivided, sizeof(ValidDivided));

	ETsRepPacketKind PacketKind;
	uint16 DividedID, FullCRC;
	uint8 Position, Count;
	bool bHasCRC;
	Reader.ExtractPacketHeader(PacketKind, DividedID, Position, Count, FullCRC, bHasCRC);

	TestTrue(TEXT("Divided kind decoded"), PacketKind == ETsRepPacketKind::Divided);
	TestEqual(TEXT("Divided ID read"), DividedID, static_cast<uint16>(0x1234));
	TestEqual(TEXT("Position read"), Position, static_cast<uint8>(2));
	TestEqual(TEXT("Count read"), Count, static_cast<uint8>(3));
	TestFalse(TEXT("No read error on a well-formed divided header"), Reader.HasReadError());
	return true;
}

// -- Bunch header (per-bunch) ---------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_BunchHeader_TruncatedReliable,
	"RepMultiThreads.ReaderTruncation.BunchHeader.TruncatedReliable",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_BunchHeader_TruncatedReliable::RunTest(const FString&)
{
	// Exactly one byte left: the reliable type byte of a final bunch whose size(+packetId) fields
	// are missing. The type byte reads; the size read goes OOB and zero-fills BunchDataSize; Pos is
	// clamped to the end so a "BunchDataSize <= GetSizeLeft()" size check (0 <= 0) would pass and
	// the envelope would be committed + ACKed as clean.
	const uint8 TruncatedBunch[] = { static_cast<uint8>(EServerRawDataType::DataType_ObjSpecify_Reliable) };
	FTsRepReader_BunchData Reader(TruncatedBunch, sizeof(TruncatedBunch));

	EServerRawDataType RawDataType;
	uint16 BunchDataSize;
	uint16 BunchPacketID;
	Reader.ExtractBunchHeader(RawDataType, BunchDataSize, BunchPacketID);

	TestTrue(TEXT("The last real byte (a reliable type) is read"), RawDataType == EServerRawDataType::DataType_ObjSpecify_Reliable);
	TestEqual(TEXT("Missing size zero-filled"), BunchDataSize, static_cast<uint16>(0));
	TestEqual(TEXT("Missing packet ID zero-filled"), BunchPacketID, static_cast<uint16>(0));
	TestEqual(TEXT("Reader reads as exhausted"), static_cast<int64>(Reader.GetSizeLeft()), static_cast<int64>(0));
	TestTrue(TEXT("...while IsValid() still reports valid (the ambiguity HasReadError resolves)"), Reader.IsValid());
	TestTrue(TEXT("Truncated bunch header is flagged as a read error"), Reader.HasReadError());
	TestEqual(TEXT("The missing size records one first error"),
		Reader.GetFirstReadErrorCountForTest(), static_cast<uint32>(1));
	TestEqual(TEXT("The missing packet ID is one suppressed cascade"),
		Reader.GetSuppressedReadCascadeCountForTest(), static_cast<uint32>(1));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_BunchHeader_ValidUnreliable,
	"RepMultiThreads.ReaderTruncation.BunchHeader.ValidUnreliable",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_BunchHeader_ValidUnreliable::RunTest(const FString&)
{
	// type(1) + size(2); unreliable types carry no packet ID.
	const uint8 ValidUnreliable[] = {
		static_cast<uint8>(EServerRawDataType::DataType_ObjSpecify),
		0x05, 0x00,
	};
	FTsRepReader_BunchData Reader(ValidUnreliable, sizeof(ValidUnreliable));

	EServerRawDataType RawDataType;
	uint16 BunchDataSize;
	uint16 BunchPacketID;
	Reader.ExtractBunchHeader(RawDataType, BunchDataSize, BunchPacketID);

	TestTrue(TEXT("Type read"), RawDataType == EServerRawDataType::DataType_ObjSpecify);
	TestEqual(TEXT("Size read"), BunchDataSize, static_cast<uint16>(5));
	TestEqual(TEXT("Unreliable bunch carries no packet ID"), BunchPacketID, static_cast<uint16>(0));
	TestFalse(TEXT("No read error on a well-formed bunch header"), Reader.HasReadError());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_BunchHeader_ValidReliable,
	"RepMultiThreads.ReaderTruncation.BunchHeader.ValidReliable",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_BunchHeader_ValidReliable::RunTest(const FString&)
{
	// type(1) + size(2) + packetId(2) for reliable types.
	const uint8 ValidReliable[] = {
		static_cast<uint8>(EServerRawDataType::DataType_ObjSpecify_Reliable),
		0x05, 0x00,
		0x2A, 0x00,
	};
	FTsRepReader_BunchData Reader(ValidReliable, sizeof(ValidReliable));

	EServerRawDataType RawDataType;
	uint16 BunchDataSize;
	uint16 BunchPacketID;
	Reader.ExtractBunchHeader(RawDataType, BunchDataSize, BunchPacketID);

	TestTrue(TEXT("Type read"), RawDataType == EServerRawDataType::DataType_ObjSpecify_Reliable);
	TestEqual(TEXT("Size read"), BunchDataSize, static_cast<uint16>(5));
	TestEqual(TEXT("Reliable packet ID read"), BunchPacketID, static_cast<uint16>(0x2A));
	TestFalse(TEXT("No read error on a well-formed bunch header"), Reader.HasReadError());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepReaderTruncation_FullPacket_TransactionalPrefix,
	"RepMultiThreads.ReaderTruncation.FullPacket.TransactionalPrefix",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepReaderTruncation_FullPacket_TransactionalPrefix::RunTest(const FString&)
{
	// A valid first bunch used to escape into the caller's output array before the truncated second
	// header marked the overall datagram invalid. Full-packet parsing must publish nothing on failure.
	FTsRepWriter_BunchData Packet;
	Packet.SerializePacketHeader(static_cast<uint16>(0), false);
	constexpr uint8 ValidPayload = 0x5A;
	Packet.SerializeBunchHeader(
		EServerRawDataType::DataType_Global, static_cast<uint16>(sizeof(ValidPayload)));
	Packet << ValidPayload;
	Packet << static_cast<uint8>(EServerRawDataType::DataType_ObjSpecify_Reliable);

	FTsRepRunnable Runnable;
	TArray<TSharedPtr<FClientSideObjData>> ReceivedObjData;
	TArray<TSharedPtr<FClientSideRawData>> ReceivedRawData;
	TestFalse(TEXT("A valid-prefix/truncated-tail Full packet is rejected"),
		Runnable.ClientReceivePacketData(
			static_cast<int32>(Packet.GetDataSize()), Packet.GetBuffer(),
			ReceivedObjData, ReceivedRawData, true));
	TestEqual(TEXT("The invalid packet publishes no object payload prefix"), ReceivedObjData.Num(), 0);
	TestEqual(TEXT("The invalid packet publishes no raw payload prefix"), ReceivedRawData.Num(), 0);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
