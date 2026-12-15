#if WITH_DEV_AUTOMATION_TESTS

#include "Misc/AutomationTest.h"
#include "Misc/ScopeExit.h"
#include "SocketSubsystem.h"
#include "TsRepHandshakeAdmission.h"
#include "TsRepPacketCompression.h"
#include "TsRepProtocal.h"
#include "TsRepSocket.h"

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPacketCompressionCodecTest,
	"RepMultiThreads.Wire.PacketCompression.BoundedCodec",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPacketCompressionCodecTest::RunTest(const FString&)
{
	using namespace TsRepPacketCompression;
	constexpr uint64 Features = TsRepWireCompat::TsRepAdvertisedFeatureBits;
	FBlock Source{}, Encoded{}, Decoded{};
	Source.Data[0] = static_cast<uint8>(EServerRawDataType::DataType_ObjSpecify1B);
	TestEqual(TEXT("Existing v3 clients keep the old format"),
		Encode(TsRepWireCompat::TsRepRequiredFeatureBitsV3, Source.Data, MaxPayloadBytes, Encoded), SIZE_T(0));
	TestEqual(TEXT("Tiny datagrams bypass the codec"),
		Encode(Features, Source.Data, MinPayloadBytes - 1, Encoded), SIZE_T(0));
	TestEqual(TEXT("Oversized inputs are rejected before reading"),
		Encode(Features, Source.Data, MaxPayloadBytes + 1, Encoded), SIZE_T(0));
	const SIZE_T Bytes = Encode(Features, Source.Data, MaxPayloadBytes, Encoded);
	if (!TestTrue(TEXT("Full-size repetitive stream saves space including its header"),
		Bytes > HeaderBytes && Bytes + MinSavings <= MaxPayloadBytes)) return false;
	TestEqual(TEXT("Decoded length matches the original"), Decode(Encoded.Data, Bytes, Decoded), MaxPayloadBytes);
	TestTrue(TEXT("Every byte round-trips"), FMemory::Memcmp(Source.Data, Decoded.Data, MaxPayloadBytes) == 0);
	for (SIZE_T End = 0; End < Bytes; ++End)
	{
		TestEqual(TEXT("A truncated block cannot publish a valid prefix"), Decode(Encoded.Data, End, Decoded), SIZE_T(0));
	}
	Encoded.Data[1] ^= 1;
	TestEqual(TEXT("An incorrect decoded length is rejected"), Decode(Encoded.Data, Bytes, Decoded), SIZE_T(0));
	Encoded.Data[2] = 0xff;
	TestEqual(TEXT("Oversized decoded length is rejected"), Decode(Encoded.Data, Bytes, Decoded), SIZE_T(0));
	for (SIZE_T Index = 0; Index < MinPayloadBytes; ++Index) Source.Data[Index] = static_cast<uint8>(Index);
	TestEqual(TEXT("An incompressible stream falls back to the old format"),
		Encode(Features, Source.Data, MinPayloadBytes, Encoded), SIZE_T(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPacketCompressionProofTest,
	"RepMultiThreads.Wire.PacketCompression.ProvenCapability",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepPacketCompressionProofTest::RunTest(const FString&)
{
	using namespace TsRepHandshakeAdmission;
	FState State;
	FTsRepEndpointKey Endpoint;
	if (!TestTrue(TEXT("Valid endpoint"), FTsRepEndpointKey::Parse(TEXT("127.0.0.1"), 43001, Endpoint, true))) return false;
	uint64 Generation = 0;
	if (!TestTrue(TEXT("Port admitted"), State.TryAdmit(1, Endpoint.GetAddressOnly(), Endpoint, 12, 13,
		10.0, 5.0, 3, 2, Generation) == EResult::Admitted)) return false;
	const FHandle Handle{1, Endpoint, 13, Generation, 12};
	const FGuid Challenge(1, 2, 3, 4);
	TestTrue(TEXT("Capability bound to a pending proof"),
		State.BindChallenge(Handle, Challenge, TsRepWireCompat::TsRepAdvertisedFeatureBits));
	TestTrue(TEXT("Challenge delivered"), State.MarkChallengeSent(Handle, Challenge, 10.0, 5.0));
	FHandle Proven;
	uint64 Features = MAX_uint64;
	TestFalse(TEXT("Stale session rejected"), State.ConsumeChallenge(1, Endpoint, 11, 13,
		Challenge, 11.0, Proven, &Features));
	TestEqual(TEXT("Stale proof yields no capability"), Features, uint64(0));
	TestTrue(TEXT("Exact proof accepted"), State.ConsumeChallenge(1, Endpoint, 12, 13,
		Challenge, 11.0, Proven, &Features));
	TestEqual(TEXT("Client capabilities follow the proof"), Features, TsRepWireCompat::TsRepAdvertisedFeatureBits);
	TestFalse(TEXT("Proof cannot be reused"), State.ConsumeChallenge(1, Endpoint, 12, 13,
		Challenge, 11.1, Proven, &Features));
	TestEqual(TEXT("Consumed proof yields no capability"), Features, uint64(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepPacketCompressionReceiveTest,
	"RepMultiThreads.Wire.PacketCompression.LivePropertyAndRpc",
	EAutomationTestFlags::ClientContext | EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FTsRepPacketCompressionReceiveTest::RunTest(const FString&)
{
	TUniquePtr<FTsRepRunnable> Runnable = MakeUnique<FTsRepRunnable>();
	Runnable->CachedThreadId = FPlatformTLS::GetCurrentThreadId();
	Runnable->ClientSocket = TsRepSocket::CreateBound(FNetworkProtocolTypes::IPv4, 0, false, 65536, 65536);
	if (!TestNotNull(TEXT("Isolated receiver"), Runnable->ClientSocket)) return false;
	ON_SCOPE_EXIT { Runnable->DestroyClientSocket(); };
	constexpr uint64 Session = 13451;
	Runnable->ActiveWireSessionId.Store(Session);
	Runnable->ClientSessionGeneration.Store(3);
	TArray<uint16> Receipts;
	Runnable->ClientPacketCommitForTests = [&](uint16, uint16 PacketId, uint16, EServerRawDataType)
	{
		Receipts.Add(PacketId);
	};
	TArray<TSharedPtr<FClientSideObjData>> Objects;
	TArray<TSharedPtr<FClientSideRawData>> RPCs;

	FTsRepWriter_BunchData Merged;
	FNetworkGUID Guid;
	Guid.ObjectId = 127;
	uint8 PropertyBytes[256] = {1, 2, 3, 4};
	FTsRepWriter_ServerSideData Property(0, Guid);
	Property << FString();
	Property.CopyFrom(PropertyBytes, sizeof(PropertyBytes));
	Merged.SerializeBunchHeader(EServerRawDataType::DataType_ObjSpecify1B_Reliable,
		static_cast<uint16>(Property.GetDataSize()), uint16(20));
	Merged.CopyFrom(Property.GetData(), Property.GetDataSize());
	constexpr EServerRawDataType RpcType = EServerRawDataType::DataType_RPC_ObjNetMulticast_Reliable;
	uint32 Argument = 42;
	const TArray<uint8> RpcData = FTsRepRPCArchive::GenerateRPCDataBuffer(RpcType, Guid, 1, &Argument, sizeof(Argument));
	Merged.SerializeBunchHeader(RpcType, static_cast<uint16>(RpcData.Num()), uint16(21));
	Merged.CopyFrom(RpcData.GetData(), RpcData.Num());
	TsRepPacketCompression::FBlock Encoded;
	const SIZE_T Bytes = TsRepPacketCompression::Encode(TsRepWireCompat::TsRepAdvertisedFeatureBits,
		Merged.GetData(), Merged.GetDataSize(), Encoded);
	if (!TestTrue(TEXT("Bunches compressed"), Bytes > TsRepPacketCompression::HeaderBytes)) return false;
	auto Receive = [&](uint64 WireSession, const void* Buffer, SIZE_T Count)
	{
		FTsRepWriter_BunchData Datagram;
		Datagram.SerializePacketHeader(WireSession, FTsRepUtils::ComputeDatagramCRC16(Buffer, Count), true);
		Datagram.CopyFrom(Buffer, Count);
		return Runnable->ClientReceivePacketData(static_cast<int32>(Datagram.GetDataSize()), Datagram.GetBuffer(),
			Objects, RPCs, false, false, 0);
	};
	TestFalse(TEXT("Old session rejected"), Receive(Session - 1, Encoded.Data, Bytes));
	TestFalse(TEXT("Truncated block rejected even with a matching wire CRC"), Receive(Session, Encoded.Data, Bytes - 1));
	TestTrue(TEXT("No partial receipts or results"), Receipts.IsEmpty() && Objects.IsEmpty() && RPCs.IsEmpty());
	if (!TestTrue(TEXT("Live packet accepted"), Receive(Session, Encoded.Data, Bytes))) return false;
	TestTrue(TEXT("Reliable IDs retained in order"), Receipts == TArray<uint16>{20, 21});
	TestTrue(TEXT("Property bytes survive temporary buffer lifetime"), Objects.Num() == 1 &&
		Objects[0]->DataSize == sizeof(PropertyBytes) &&
		FMemory::Memcmp(Objects[0]->Data, PropertyBytes, sizeof(PropertyBytes)) == 0);
	TestTrue(TEXT("Reliable RPC queued once"), RPCs.Num() == 1 && RPCs[0]->PacketID == 21);
	TestTrue(TEXT("Original uncompressed stream remains supported"), Receive(Session, Merged.GetData(), Merged.GetDataSize()));
	TestEqual(TEXT("Retry in the old format remains deduplicated"), RPCs.Num(), 1);
	return true;
}

#endif
