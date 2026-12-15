// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Automation tests for wire-compatibility handling of untrusted/version-skewed peer input.
// Console shortcut: Automation RunTests RepMultiThreads.WireCompat
//
// Each test locks down a specific live regression:
//   ReliabilityReport.*  Msg_ClientReliabilityReport OOB ensure at Pos 61 (Size 61), 2026-07-27.
//                        A pre-2026-06-25 client sent a 6-field report; the server read 11.
//   RouterDispatch.*     Lord router "Unknown Message Type 79" ensure + the remotely-reachable
//                        check(0) on RouterMsg_UniversalTravelFailedAlert, 2026-07-26.

#include "Misc/AutomationTest.h"
#include "TsRep.h"
#include "TsRepRouter.h"
#include "TsRepRouterQueuePolicy.h"
#include "TsRepHandshakeAdmission.h"
#include "TsRepClientHandshakePolicy.h"
#include "TsRepProtocal.h"
#include "TsRepWireCompat.h"
#include "TsRepEndpoint.h"
#include "SocketSubsystem.h"
#include "TsRepThread.h"
#include "RepUtils.h"
#include "Misc/ScopeExit.h"

#include <type_traits>
#include <initializer_list>

#if WITH_DEV_AUTOMATION_TESTS

extern bool GIsTsRepThreadMultiThreadsEnabled;
extern TMap<ETsRepFunType, FTsRepThreadPair> TsRepThreadList;

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepThreadLifecycle_RepeatedInit,
	"RepMultiThreads.WireCompat.ThreadLifecycle.RepeatedInit",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepThreadLifecycle_RepeatedInit::RunTest(const FString&)
{
	// 仅在空白测试宿主中创建本测试的线程，不触碰正在运行的游戏会话。
	if (FTsRep::Thread().Num() != 0 || FTsRep::Cache().NetDriver)
	{
		AddError(TEXT("请在没有游戏会话的独立测试宿主中运行线程生命周期测试"));
		return false;
	}
	const bool bSavedMultiThreads = GIsTsRepThreadMultiThreadsEnabled;
	const bool bSavedKickSent = FTsRepUtils::IsIncompatibleServerKickSent();
	ON_SCOPE_EXIT
	{
		FTsRep::Thread().Stop();
		GIsTsRepThreadMultiThreadsEnabled = bSavedMultiThreads;
		if (bSavedKickSent) FTsRepUtils::MarkIncompatibleServerKickSent();
		else FTsRepUtils::ClearIncompatibleServerKickSent();
	};
	const ETsRepFunType Types[] = { ERepFun_Main, ERepFun_Variables, ERepFun_ObjPlayer_Tier1,
		ERepFun_ObjPlayer_Tier2, ERepFun_ObjPlayer_Tier3, ERepFun_ObjPlayer_TierMax, ERepFun_RPCs, ERepFun_Profile };
	for (const bool bMultiThreads : { true, false })
	{
		GIsTsRepThreadMultiThreadsEnabled = bMultiThreads;
		FTsRepUtils::MarkIncompatibleServerKickSent();
		// Diagnostics and pre-bootstrap lookups must not start a session or consume the kick flag.
		for (const ETsRepFunType Type : Types)
		{
			TestNull(TEXT("Lookup before Init has no worker"), FTsRep::Thread()[Type]);
		}
		TestEqual(TEXT("Lookups leave the worker registry empty"), FTsRep::Thread().Num(), 0);
		TestTrue(TEXT("Lookups preserve the prior session flag"), FTsRepUtils::IsIncompatibleServerKickSent());
		FTsRepRunnable* Main = FTsRep::Thread().Init(ERepFun_Main);
		if (!TestNotNull(TEXT("创建 Main"), Main)) return false;
		TestFalse(TEXT("新的 Main 生命周期清除一次性踢出标志"), FTsRepUtils::IsIncompatibleServerKickSent());
		FTsRepUtils::MarkIncompatibleServerKickSent();
		TMap<ETsRepFunType, FTsRepRunnable*> Workers;
		for (const ETsRepFunType Type : Types)
		{
			FTsRepRunnable* Worker = FTsRep::Thread().Init(Type);
			if (!TestNotNull(TEXT("初始化所有逻辑类型"), Worker)) return false;
			Workers.Add(Type, Worker);
			if (!bMultiThreads) TestTrue(TEXT("单线程所有类型共用原 Main"), Worker == Main);
		}
		for (int32 Travel = 0; Travel < 3; ++Travel)
		{
			for (const ETsRepFunType Type : Types)
			{
				TestTrue(TEXT("连续切图复用同一个工作线程对象"), FTsRep::Thread().Init(Type) == Workers[Type]);
				TestTrue(TEXT("切图不重置一次性踢出标志"), FTsRepUtils::IsIncompatibleServerKickSent());
			}
			TestEqual(TEXT("重复初始化不新增或替换线程"), FTsRep::Thread().Num(), bMultiThreads ? 8 : 1);
			TestTrue(TEXT("复用后线程仍在运行"), Main->IsRunning());
		}
		FTsRep::Thread().Stop();
		TestEqual(TEXT("测试线程全部退出并清空"), FTsRep::Thread().Num(), 0);
	}
	// 单线程模式下，首次请求非 Main 类型也只能创建一个主线程。
	FTsRepRunnable* First = FTsRep::Thread().Init(ERepFun_Variables);
	if (!TestNotNull(TEXT("非 Main 类型可以首次创建共享主线程"), First)) return false;
	TestTrue(TEXT("随后请求 Main 复用已有线程"), FTsRep::Thread().Init(ERepFun_Main) == First);
	TestEqual(TEXT("非 Main 首次初始化没有多建线程"), FTsRep::Thread().Num(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepThreadLifecycle_InvalidExistingWorker,
	"RepMultiThreads.WireCompat.ThreadLifecycle.InvalidExistingWorker",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepThreadLifecycle_InvalidExistingWorker::RunTest(const FString&)
{
	if (FTsRep::Thread().Num() != 0 || FTsRep::Cache().NetDriver)
	{
		AddError(TEXT("请在没有游戏会话的独立测试宿主中运行线程生命周期测试"));
		return false;
	}
	const bool bSavedMultiThreads = GIsTsRepThreadMultiThreadsEnabled;
	GIsTsRepThreadMultiThreadsEnabled = true;
	ON_SCOPE_EXIT
	{
		FTsRep::Thread().Stop();
		GIsTsRepThreadMultiThreadsEnabled = bSavedMultiThreads;
	};
	AddExpectedError(TEXT("Cannot reuse invalid or stopped worker"), EAutomationExpectedErrorFlags::Contains, 2);
	FTsRepThreadPair& Partial = TsRepThreadList.Add(ERepFun_Variables);
	FTsRepRunnable* PartialRunnable = Partial.Get();
	TestNull(TEXT("初始化不完整的线程仍然被拒绝"), FTsRep::Thread().Init(ERepFun_Variables));
	TestTrue(TEXT("不能覆盖异常线程对象"), Partial.Get() == PartialRunnable);
	FTsRepRunnable* Worker = FTsRep::Thread().Init(ERepFun_RPCs);
	if (!TestNotNull(TEXT("创建待停止的测试线程"), Worker)) return false;
	TsRepThreadList[ERepFun_RPCs].RequestStop();
	TestNull(TEXT("已请求停止的线程仍然被拒绝"), FTsRep::Thread().Init(ERepFun_RPCs));
	TestEqual(TEXT("异常分支不增加线程"), FTsRep::Thread().Num(), 2);
	return true;
}

namespace
{
	// Builds a reliability-report payload with exactly the field groups a given client vintage
	// would send. The reader is handed only the payload (the caller in ReadMessageFromClient has
	// already consumed the router/DSPort/watermark/type/port prefix), so these buffers start at
	// GapDelta, matching what HandleClientReliabilityReport actually sees.
	enum class EReportVintage : uint8
	{
		CoreOnly,        // pre-2026-06-25: six uint64 deltas, nothing else
		CorePlusObjData, // 2026-06-25 .. 2026-07-23: + four obj-data uint64
		Full,            // 2026-07-24 onward: + uint8 real-time loss gauge
	};

	TArray<uint8> BuildReportPayload(const EReportVintage Vintage)
	{
		FTsRepWriter Writer;
		// Distinct sentinel values so a mis-ordered read is visible, not silently plausible.
		Writer << static_cast<uint64>(11);
		Writer << static_cast<uint64>(22);
		Writer << static_cast<uint64>(33);
		Writer << static_cast<uint64>(44);
		Writer << static_cast<uint64>(55);
		Writer << static_cast<uint64>(66);
		if (Vintage != EReportVintage::CoreOnly)
		{
			Writer << static_cast<uint64>(77);
			Writer << static_cast<uint64>(88);
			Writer << static_cast<uint64>(99);
			Writer << static_cast<uint64>(1234);
		}
		if (Vintage == EReportVintage::Full)
		{
			Writer << static_cast<uint8>(42);
		}
		TArray<uint8> Payload;
		Payload.Append(Writer.GetBuffer(), Writer.GetDataSize());
		return Payload;
	}

	// Shorthand; TestEqual has no enum-class overload so the assertions compare with == below.
	TsRepWireCompat::ERouterDispatch Classify(const ERouterMsgType RouterMsgType)
	{
		return TsRepWireCompat::ClassifyRouterMsgType(RouterMsgType);
	}

	TArray<uint8> CopyWriterBuffer(const FTsRepWriter& Writer)
	{
		TArray<uint8> Result;
		Result.Append(Writer.GetBuffer(), Writer.GetDataSize());
		return Result;
	}

	// Builds an endpoint key directly, so the pure identity/canonicalization rules can be tested
	// without a live socket. Bytes beyond sixteen are ignored; missing bytes stay zero.
	FTsRepEndpointKey MakeEndpointKey(
		const uint8 Family,
		const std::initializer_list<uint8> Bytes,
		const uint16 Port,
		const uint32 ScopeId = 0)
	{
		FTsRepEndpointKey Key;
		Key.Family = Family;
		Key.Port = Port;
		Key.ScopeId = ScopeId;
		int32 Index = 0;
		for (const uint8 Byte : Bytes)
		{
			if (Index >= 16)
			{
				break;
			}
			Key.Address[Index++] = Byte;
		}
		return Key;
	}

	// Builds a socket address for a literal via the live subsystem. Returns null when the
	// subsystem is unavailable or the platform refuses the literal, so callers can skip.
	TSharedPtr<FInternetAddr> MakeInternetAddr(const FString& Text, const uint16 Port)
	{
		ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
		if (!Subsystem)
		{
			return nullptr;
		}
		const FName Protocol = Text.Contains(TEXT(":"))
			? FNetworkProtocolTypes::IPv6
			: FNetworkProtocolTypes::IPv4;
		TSharedRef<FInternetAddr> Address = Subsystem->CreateInternetAddr(Protocol);
		bool bValid = false;
		Address->SetIp(*Text, bValid);
		if (!bValid)
		{
			return nullptr;
		}
		Address->SetPort(Port);
		return Address;
	}

	TArray<uint8> BuildClientDatagram(
		const ERouterMsgType RouterMsgType,
		const bool bWatermarkEnabled = true,
		const EClientSendMessageType ClientMessageType = Msg_HandShake,
		const bool bHasCRC = false,
		const ETsRPCReliability RpcReliability = ETsRPCReliability::Unreliable,
		const uint16 DSPort = 1001,
		const uint16 ServerPort = 7777,
		const uint32 RpcNetGUIDObjectId = 456,
		const uint32 ProtocolVersion = TsRepWireCompat::TsRepProtocolVersion,
		const uint64 FeatureBits = TsRepWireCompat::TsRepRequiredFeatureBitsV3,
		const uint64 WireSessionId = 0x123456789ABCDEF0ull,
		const uint64 PlayerId = 0x1122334455667788ull)
	{
		FTsRepWriter Writer;
		uint8 RawRouterMsgType = static_cast<uint8>(RouterMsgType);
		const bool bHasWireSession = WireSessionId != 0 &&
			(RouterMsgType == RouterMsg_ClientHeartbeat ||
				(RouterMsgType == RouterMsg_ClientMessage && ClientMessageType != Msg_Port));
		if (bHasCRC)
		{
			RawRouterMsgType |= TSREP_ROUTERMSG_HASCRC_FLAG;
		}
		if (bHasWireSession)
		{
			RawRouterMsgType |= TSREP_ROUTERMSG_HAS_WIRE_SESSION_FLAG;
		}
		Writer << RawRouterMsgType;
		if (bHasWireSession)
		{
			Writer << WireSessionId;
		}
		Writer << DSPort;

		if (RouterMsgType == RouterMsg_ClientHeartbeat)
		{
			Writer << ServerPort;
			// v3: every client frame carries the opaque server-assigned PlayerId.
			Writer << PlayerId;
		}
		else if (RouterMsgType == RouterMsg_ClientMessage)
		{
			// Protocol v2 fixes this byte in the frame; the boolean selects only its value.
			Writer << static_cast<uint8>(bWatermarkEnabled ? 42 : 0);
			Writer << ClientMessageType;
			Writer << ServerPort;
			Writer << PlayerId;

			switch (ClientMessageType)
			{
			case Msg_HandShake:
				{
					FGuid Challenge(1, 2, 3, 4);
					Writer << Challenge;
					break;
				}
			case Msg_Port:
				Writer << static_cast<uint16>(123);
				Writer << static_cast<uint64>(0x123456789ABCDEF0ull);
				{
					FGuid BootstrapSecret(5, 6, 7, 8);
					Writer << BootstrapSecret;
				}
				Writer << ProtocolVersion;
				Writer << FeatureBits;
				break;
			case Msg_GlobalAck:
			case Msg_PlayerSpecifyAck:
			case Msg_RawDataPacketIDMissingCheck:
			case Msg_DividedPacketIDMissing:
			case Msg_DividedPacketIDAcked:
				Writer << static_cast<uint16>(123);
				break;
			case Msg_ObjSpecifyAck:
			case Msg_NetGUIDAck:
			case Msg_NetGUIDNotAck:
				{
					Writer << static_cast<uint16>(123);
					FNetworkGUID NetGUID;
					NetGUID.ObjectId = 456;
					Writer << NetGUID;
					break;
				}
			case Msg_ClientReliabilityReport:
				for (int32 FieldIndex = 0; FieldIndex < 6; ++FieldIndex)
				{
					Writer << static_cast<uint64>(FieldIndex + 1);
				}
				break;
			case Msg_ServerRPC:
			case Msg_ObjServerRPC:
				{
					FNetworkGUID NetGUID;
					NetGUID.ObjectId = RpcNetGUIDObjectId;
					Writer << NetGUID;
					Writer << static_cast<uint16>(123);
					Writer << RpcReliability;
					if (RpcReliability != ETsRPCReliability::Unreliable)
					{
						Writer << static_cast<REL_RPCID_TYPE>(7);
					}
					if (ClientMessageType == Msg_ObjServerRPC)
					{
						const ETsRPCDataType ObjRpcType = FTsRPCTypeHelper_SelectCompactTier(
							TsRPC_ObjServer, NetGUID.ObjectId);
						if (FTsRPCTypeHelper_Is1Byte(ObjRpcType))
						{
							Writer << static_cast<uint8>(NetGUID.ObjectId);
						}
						else if (FTsRPCTypeHelper_Is2Byte(ObjRpcType))
						{
							Writer << static_cast<uint16>(NetGUID.ObjectId);
						}
						else
						{
							Writer << NetGUID;
						}
						Writer << static_cast<uint16>(321);
					}
					break;
				}
			default:
				break;
			}
		}

		if (bHasCRC)
		{
			Writer << static_cast<uint16>(0xBEEF);
		}
		return CopyWriterBuffer(Writer);
	}

	TArray<uint8> BuildUniversalRecord(
		const ERouterTransferDataType TransferType,
		const int32 ExtraPayloadBytes = 0)
	{
		FTsRepWriter Writer;
		Writer << TransferType;
		Writer << static_cast<uint16>(2001);
		FNetworkGUID NetGUID;
		NetGUID.ObjectId = 3001;
		Writer << NetGUID;

		if (TransferType == RouterTransfer_PlayerTravel)
		{
			Writer << static_cast<uint16>(2002);
			Writer << static_cast<uint16>(UniversalTravel_Pending);
		}
		else if (TransferType == RouterTransfer_ClientMessage)
		{
			FTsRepRouterRoute Route;
			Route.DSPort = 1001;
			Route.DSInstance = FGuid(1, 2, 3, 4);
			Route.PlayerId = 123;
			Route.PrimarySessionToken = 456;
			Route.EndpointGeneration = 789;
			Route.WireSessionId = 987;
			Route.Endpoint = MakeEndpointKey(4, { 127, 0, 0, 1 }, 60000);
			TsRepRouterProtocol::WriteRoute(Writer, Route);
			Writer << static_cast<uint8>(0);
			Writer << static_cast<uint8>(0x42); // A client message must carry a payload.
		}

		if (ExtraPayloadBytes > 0)
		{
			TArray<uint8> Padding;
			Padding.AddZeroed(ExtraPayloadBytes);
			Writer.CopyFrom(Padding.GetData(), Padding.Num());
		}
		return CopyWriterBuffer(Writer);
	}

	TArray<uint8> BuildUniversalBatchDatagram(
		const TArray<TArray<uint8>>& Records,
		const int32 DeclaredRecordCount = INDEX_NONE,
		const int32 FirstRecordSizeDelta = 0,
		const int32 TrailingBytes = 0)
	{
		FTsRepWriter Writer;
		TsRepRouterProtocol::WriteSlaveHeader(Writer, RouterMsg_SlaveUniversalDataBatch,
			1001, 9528, FGuid(1, 2, 3, 4), FGuid(5, 6, 7, 8));
		const uint16 RecordCount = static_cast<uint16>(
			DeclaredRecordCount == INDEX_NONE ? Records.Num() : DeclaredRecordCount);
		Writer << RecordCount;

		for (int32 RecordIndex = 0; RecordIndex < Records.Num(); ++RecordIndex)
		{
			const TArray<uint8>& Record = Records[RecordIndex];
			const int32 SizeDelta = RecordIndex == 0 ? FirstRecordSizeDelta : 0;
			const uint16 RecordSize = static_cast<uint16>(Record.Num() + SizeDelta);
			Writer << RecordSize;
			Writer.CopyFrom(Record.GetData(), Record.Num());
		}

		if (TrailingBytes > 0)
		{
			TArray<uint8> Trailing;
			Trailing.AddZeroed(TrailingBytes);
			Writer.CopyFrom(Trailing.GetData(), Trailing.Num());
		}
		return CopyWriterBuffer(Writer);
	}

	bool ValidateSlaveDatagram(
		const TArray<uint8>& Datagram,
		TsRepWireCompat::FValidatedSlaveMessage& OutMessage)
	{
		if (Datagram.IsEmpty())
		{
			OutMessage = TsRepWireCompat::FValidatedSlaveMessage{};
			return false;
		}

		FTsRepReader Reader(Datagram.GetData(), Datagram.Num(), false);
		ERouterMsgType RouterMsgType = RouterMsg_SlaveHeartbeat;
		Reader << RouterMsgType;
		return !Reader.HasReadError() && TsRepWireCompat::ValidateSlaveMessagePayload(
			RouterMsgType,
			Reader,
			Datagram.Num(),
			OutMessage);
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_SchemaEnvelope_Validation,
	"RepMultiThreads.WireCompat.SchemaEnvelope.Validation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_SchemaEnvelope_Validation::RunTest(const FString&)
{
	FTsRepArchive Sender;
	FTsRepArchive MatchingReceiver;
	FTsRepArchive DifferentReceiver;
	FTsRepArchive DifferentPolicyReceiver;
	Sender.AddNetType(TEXT("Health"), NS_Number, Reliable_All);
	MatchingReceiver.AddNetType(TEXT("Health"), NS_Number, Reliable_All);
	DifferentReceiver.AddNetType(TEXT("Health"), NS_String, Reliable_All);
	DifferentPolicyReceiver.AddNetType(
		TEXT("Health"), NS_Number, Reliable_None, true, COND_SkipOwner, Visible_Owner);

	TestEqual(TEXT("Identical schemas have the same stable wire fingerprint"),
		Sender.GetWireSchemaFingerprint(), MatchingReceiver.GetWireSchemaFingerprint());
	TestNotEqual(TEXT("A property type change alters the schema fingerprint"),
		Sender.GetWireSchemaFingerprint(), DifferentReceiver.GetWireSchemaFingerprint());
	TestEqual(TEXT("Delivery-policy differences do not alter the decode-layout fingerprint"),
		Sender.GetWireSchemaFingerprint(), DifferentPolicyReceiver.GetWireSchemaFingerprint());
	TestNotEqual(TEXT("The full archive fingerprint still distinguishes delivery policy"),
		Sender.GetPropertiesFingerprint(), DifferentPolicyReceiver.GetPropertiesFingerprint());

	const uint8 Payload[] = { 0x10, 0x20, 0x30 };
	FTsRepWriter Writer;
	TestTrue(TEXT("A non-empty property payload can be framed"),
		TsRepWireCompat::WriteSchemaEnvelope(
			Sender, Payload, sizeof(Payload), Writer));
	TestEqual(TEXT("The frame has a fixed-width header"),
		Writer.GetDataSize(), TsRepWireCompat::SchemaEnvelopeHeaderBytes + sizeof(Payload));

	TsRepWireCompat::FSchemaEnvelopeView View;
	TestTrue(TEXT("A matching receiver accepts the envelope"),
		TsRepWireCompat::ValidateSchemaEnvelope(
			MatchingReceiver, Writer.GetData(), Writer.GetDataSize(), View) ==
		TsRepWireCompat::ESchemaEnvelopeResult::Valid);
	TestEqual(TEXT("The envelope exposes the exact payload length"),
		View.PayloadBytes, static_cast<SIZE_T>(sizeof(Payload)));
	TestTrue(TEXT("The envelope payload is byte-exact"),
		FMemory::Memcmp(View.Payload, Payload, sizeof(Payload)) == 0);

	TestTrue(TEXT("A different property type is rejected before decode"),
		TsRepWireCompat::ValidateSchemaEnvelope(
			DifferentReceiver, Writer.GetData(), Writer.GetDataSize(), View) ==
		TsRepWireCompat::ESchemaEnvelopeResult::Mismatch);
	TestTrue(TEXT("A header with no property payload is malformed"),
		TsRepWireCompat::ValidateSchemaEnvelope(
			MatchingReceiver, Writer.GetData(), TsRepWireCompat::SchemaEnvelopeHeaderBytes, View) ==
		TsRepWireCompat::ESchemaEnvelopeResult::Malformed);

	TArray<uint8> WrongVersion;
	WrongVersion.Append(Writer.GetBuffer(), Writer.GetDataSize());
	WrongVersion[0] = TsRepWireCompat::SchemaEnvelopeVersion + 1;
	TestTrue(TEXT("An unsupported schema-envelope version is incompatible"),
		TsRepWireCompat::ValidateSchemaEnvelope(
			MatchingReceiver, WrongVersion.GetData(), WrongVersion.Num(), View) ==
		TsRepWireCompat::ESchemaEnvelopeResult::Mismatch);
	TestFalse(TEXT("A temporary unresolved dependency never consumes the decode-failure kick budget"),
		TsRepWireCompat::ShouldEscalateApplyFailure(
			ETsRepApplyOutcome::NothingApplied, 100));
	TestFalse(TEXT("The second deterministic decode failure is still retried"),
		TsRepWireCompat::ShouldEscalateApplyFailure(
			ETsRepApplyOutcome::DecodeFailed, 1));
	TestTrue(TEXT("The third deterministic decode failure escalates"),
		TsRepWireCompat::ShouldEscalateApplyFailure(
			ETsRepApplyOutcome::DecodeFailed, 2));
	TestFalse(TEXT("A zero compatibility window requires an exact protocol version"),
		TsRepWireCompat::IsCompatibleProtocol(
			TsRepWireCompat::TsRepProtocolVersion - 1,
			TsRepWireCompat::TsRepRequiredFeatureBitsV3,
			0));
	TestEqual(TEXT("The production compatibility window is disabled"),
		TsRepWireCompat::GetProtocolCompatibilityWindow(), 0u);
	TestEqual(TEXT("A caller-supplied window cannot lower the v3 boundary"),
		TsRepWireCompat::GetMinimumCompatibleProtocolVersion(100u),
		TsRepWireCompat::TsRepProtocolVersion);
	TestEqual(TEXT("A caller-supplied window cannot raise the v3 boundary"),
		TsRepWireCompat::GetMaximumCompatibleProtocolVersion(100u),
		TsRepWireCompat::TsRepProtocolVersion);
	// Revision 2 means "the 64-bit field is an IPv4-derived identity". A later revision may
	// reinterpret any field, so neither direction is safe without a negotiated codec.
	TestFalse(TEXT("The default policy rejects the pre-opaque-identity revision"),
		TsRepWireCompat::IsCompatibleProtocol(
			TsRepWireCompat::TsRepProtocolVersion - 1,
			TsRepWireCompat::TsRepRequiredFeatureBitsV3,
			TsRepWireCompat::TsRepDefaultProtocolCompatibilityWindow));
	TestTrue(TEXT("The current revision with v3 capabilities is accepted"),
		TsRepWireCompat::IsCompatibleProtocol(
			TsRepWireCompat::TsRepProtocolVersion,
			TsRepWireCompat::TsRepRequiredFeatureBitsV3,
			TsRepWireCompat::TsRepDefaultProtocolCompatibilityWindow));
	TestFalse(TEXT("A caller-supplied window cannot admit a newer revision with v3 feature bits"),
		TsRepWireCompat::IsCompatibleProtocol(
			TsRepWireCompat::TsRepProtocolVersion + 2,
			TsRepWireCompat::TsRepRequiredFeatureBitsV3,
			2));
	TestEqual(TEXT("Protocol revision distance is symmetric"),
		TsRepWireCompat::GetProtocolRevisionDistance(
			TsRepWireCompat::TsRepProtocolVersion,
			TsRepWireCompat::TsRepProtocolVersion + 2),
		2u);
	TestEqual(TEXT("Protocol revision overflow reports revisions beyond v3"),
		TsRepWireCompat::GetProtocolRevisionOverflow(
			TsRepWireCompat::TsRepProtocolVersion + 3, 1u),
		3u);
	TestEqual(TEXT("Protocol revision overflow reports revisions below v3"),
		TsRepWireCompat::GetProtocolRevisionOverflow(0u, 1u),
		TsRepWireCompat::TsRepOpaqueIdentityMinimumProtocolVersion);
	TestEqual(TEXT("Only the implemented protocol revision has no overflow"),
		TsRepWireCompat::GetProtocolRevisionOverflow(
			TsRepWireCompat::TsRepProtocolVersion, 1u),
		0u);
	TestEqual(TEXT("A newer protocol overflows even with a caller-supplied window"),
		TsRepWireCompat::GetProtocolRevisionOverflow(
			TsRepWireCompat::TsRepProtocolVersion + 1, 2u),
		1u);
	TestFalse(TEXT("A protocol outside the implemented revision remains incompatible"),
		TsRepWireCompat::IsCompatibleProtocol(
			TsRepWireCompat::TsRepProtocolVersion + 3,
			TsRepWireCompat::TsRepRequiredFeatureBitsV3,
			2));
	TestFalse(TEXT("An unfinalized local schema cannot declare the peer incompatible"),
		TsRepWireCompat::ShouldEscalateSchemaEnvelopeFailure(
			TsRepWireCompat::ESchemaEnvelopeResult::Mismatch, false, 100));
	TestFalse(TEXT("A single malformed envelope is dropped without disconnecting"),
		TsRepWireCompat::ShouldEscalateSchemaEnvelopeFailure(
			TsRepWireCompat::ESchemaEnvelopeResult::Malformed, true, 1));
	TestTrue(TEXT("Three consecutive invalid envelopes against a finalized schema escalate"),
		TsRepWireCompat::ShouldEscalateSchemaEnvelopeFailure(
			TsRepWireCompat::ESchemaEnvelopeResult::Mismatch, true, 3));

	FTsRepArchive TwoPropertySender;
	FTsRepArchive PartiallyPopulatedReceiver;
	TwoPropertySender.AddNetType(TEXT("Health"), NS_Number, Reliable_All);
	TwoPropertySender.AddNetType(TEXT("Mana"), NS_Number, Reliable_All);
	PartiallyPopulatedReceiver.AddNetType(TEXT("Health"), NS_Number, Reliable_All);
	FTsRepWriter TwoPropertyWriter;
	TestTrue(TEXT("A two-property schema can be framed"),
		TsRepWireCompat::WriteSchemaEnvelope(
			TwoPropertySender, Payload, sizeof(Payload), TwoPropertyWriter));
	TsRepWireCompat::FSchemaEnvelopeView PartialView;
	TestTrue(TEXT("The partial receiver reports a mismatch"),
		TsRepWireCompat::ValidateSchemaEnvelope(
			PartiallyPopulatedReceiver,
			TwoPropertyWriter.GetData(),
			TwoPropertyWriter.GetDataSize(),
			PartialView) == TsRepWireCompat::ESchemaEnvelopeResult::Mismatch);
	TestFalse(TEXT("A remote property count greater than the local count keeps the schema unfinalized"),
		TsRepWireCompat::IsLocalSchemaFinalizedForEnvelopeFailure(
			PartiallyPopulatedReceiver, PartialView));
	PartiallyPopulatedReceiver.AddNetType(TEXT("Mana"), NS_Number, Reliable_All);
	TestTrue(TEXT("The completed receiver accepts the same envelope"),
		TsRepWireCompat::ValidateSchemaEnvelope(
			PartiallyPopulatedReceiver,
			TwoPropertyWriter.GetData(),
			TwoPropertyWriter.GetDataSize(),
			PartialView) == TsRepWireCompat::ESchemaEnvelopeResult::Valid);
	TestTrue(TEXT("A valid envelope explicitly finalizes the current receiver schema epoch"),
		PartiallyPopulatedReceiver.IsWireSchemaFinalized());
	const uint32 FinalizedGeneration =
		PartiallyPopulatedReceiver.GetWireSchemaGeneration();
	PartiallyPopulatedReceiver.AddNetType(TEXT("Armor"), NS_Number, Reliable_All);
	TestNotEqual(TEXT("Schema mutation advances the wire epoch"),
		PartiallyPopulatedReceiver.GetWireSchemaGeneration(), FinalizedGeneration);
	TestFalse(TEXT("Schema mutation clears finalization until the new layout validates"),
		PartiallyPopulatedReceiver.IsWireSchemaFinalized());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ReliableCache_SchemaMutation,
	"RepMultiThreads.WireCompat.SchemaEnvelope.ReliableCacheInvalidatedOnMutation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ReliableCache_SchemaMutation::RunTest(const FString&)
{
	FTsRepArchive Archive;
	Archive.AddNetType(TEXT("Health"), NS_Number, Reliable_All);
	const TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> SchemaEpoch =
		Archive.GetWireSchemaEpoch();
	const uint32 EncodedGeneration = Archive.GetWireSchemaGeneration();
	const uint8 CachedPayload[] = { 0x10, 0x20, 0x30 };

	FServerSideClientInfo Client(1, 42);
	Client.AddCachedRawData(
		EServerRawDataType::DataType_Global,
		1,
		CachedPayload,
		sizeof(CachedPayload),
		HIGH_PRIORITY,
		0,
		SchemaEpoch,
		EncodedGeneration);
	TestEqual(TEXT("The reliable payload is initially cached"),
		Client.GetCachedRawDataCount(), 1);

	Archive.AddNetType(TEXT("Mana"), NS_Number, Reliable_All);
	EServerRawDataType OutRawDataType = EServerRawDataType::DataType_None;
	SIZE_T OutDataSize = 0;
	int32 OutRetryCount = 0;
	const TArray<uint8> StaleResend = Client.FetchCachedRawData(
		OutRawDataType, 1, OutDataSize, OutRetryCount);
	TestTrue(TEXT("A reliable payload encoded before AddNetType is not reused"),
		StaleResend.IsEmpty());
	TestEqual(TEXT("Fetching a stale schema entry removes it from the cache"),
		Client.GetCachedRawDataCount(), 0);
	TestEqual(TEXT("A stale fetch reports zero bytes"),
		OutDataSize, static_cast<SIZE_T>(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_WireSession_PacketHeaders,
	"RepMultiThreads.WireCompat.WireSession.PacketHeaders",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_WireSession_PacketHeaders::RunTest(const FString&)
{
	constexpr uint64 WireSessionId = 0x0123456789ABCDEFull;
	constexpr uint16 CRC16 = 0xBEEF;
	constexpr uint16 DividedId = 77;

	FTsRepWriter_BunchData FullWriter;
	FullWriter.SerializePacketHeader(WireSessionId, CRC16, true);
	FullWriter << static_cast<uint8>(0x44);
	FTsRepReader_BunchData FullReader(
		FullWriter.GetData(), FullWriter.GetDataSize());
	ETsRepPacketKind PacketKind = ETsRepPacketKind::Divided;
	uint64 ParsedWireSessionId = 0;
	bool bHasWireSession = false;
	uint16 ParsedDividedId = 0;
	uint8 Position = 0;
	uint8 Count = 0;
	uint16 ParsedCRC16 = 0;
	bool bHasCRC = false;
	FullReader.ExtractPacketHeader(
		PacketKind, ParsedWireSessionId, bHasWireSession,
		ParsedDividedId, Position, Count, ParsedCRC16, bHasCRC);
	TestTrue(TEXT("The full packet kind round-trips"), PacketKind == ETsRepPacketKind::Full);
	TestTrue(TEXT("The full packet advertises a wire session"), bHasWireSession);
	TestEqual(TEXT("The full packet wire session round-trips"), ParsedWireSessionId, WireSessionId);
	TestTrue(TEXT("The full packet advertises its CRC"), bHasCRC);
	TestEqual(TEXT("The full packet CRC round-trips"), ParsedCRC16, CRC16);
	TestEqual(TEXT("Only the full payload remains after header extraction"),
		FullReader.GetSizeLeft(), static_cast<SIZE_T>(1));

	FTsRepWriter_BunchData DividedWriter;
	const int32 DividedHeaderBytes = DividedWriter.SerializePacketHeader(
		ETsRepPacketKind::Divided, WireSessionId, DividedId, 1, 3, CRC16, true);
	TestEqual(TEXT("The divided header includes marker, session, fragment fields, and CRC"),
		DividedHeaderBytes,
		static_cast<int32>(sizeof(uint8) + sizeof(uint64) + sizeof(uint16) +
			2 * sizeof(uint8) + sizeof(uint16)));
	FTsRepReader_BunchData DividedReader(
		DividedWriter.GetData(), DividedWriter.GetDataSize());
	DividedReader.ExtractPacketHeader(
		PacketKind, ParsedWireSessionId, bHasWireSession,
		ParsedDividedId, Position, Count, ParsedCRC16, bHasCRC);
	TestTrue(TEXT("The divided packet kind round-trips"), PacketKind == ETsRepPacketKind::Divided);
	TestEqual(TEXT("The divided packet session round-trips"), ParsedWireSessionId, WireSessionId);
	TestEqual(TEXT("The divided packet id round-trips"), ParsedDividedId, DividedId);
	TestEqual(TEXT("The divided position round-trips"), static_cast<int32>(Position), 1);
	TestEqual(TEXT("The divided count round-trips"), static_cast<int32>(Count), 3);

	FTsRepReader_BunchData TruncatedReader(
		FullWriter.GetData(), sizeof(uint8) + sizeof(uint32));
	TruncatedReader.ExtractPacketHeader(
		PacketKind, ParsedWireSessionId, bHasWireSession,
		ParsedDividedId, Position, Count, ParsedCRC16, bHasCRC);
	TestTrue(TEXT("A truncated wire-session field fails closed"), TruncatedReader.HasReadError());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_WireSession_ControlAndReceivePolicy,
	"RepMultiThreads.WireCompat.WireSession.ControlAndReceivePolicy",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_WireSession_ControlAndReceivePolicy::RunTest(const FString&)
{
	constexpr uint64 ActiveSession = 0x0123456789ABCDEFull;
	FTsRepWriter Heartbeat;
	Heartbeat << static_cast<uint8>(Msg_Heartbeat);
	Heartbeat << ActiveSession;

	uint8 Marker = 0;
	uint64 ParsedSession = 0;
	TestTrue(TEXT("An exact heartbeat control frame parses"),
		TsRepWireCompat::ParseServerSessionControlFrame(
			Heartbeat.GetData(), Heartbeat.GetDataSize(), Marker, ParsedSession));
	TestEqual(TEXT("The heartbeat marker round-trips"), Marker, static_cast<uint8>(Msg_Heartbeat));
	TestEqual(TEXT("The heartbeat session round-trips"), ParsedSession, ActiveSession);
	TestTrue(TEXT("An exact active heartbeat is actionable"),
		TsRepWireCompat::IsServerSessionControlFrameForActiveSession(
			Heartbeat.GetData(), Heartbeat.GetDataSize(), ActiveSession, Marker));
	TestFalse(TEXT("A predecessor heartbeat cannot act in the current session"),
		TsRepWireCompat::IsServerSessionControlFrameForActiveSession(
			Heartbeat.GetData(), Heartbeat.GetDataSize(), ActiveSession + 1, Marker));
	TestFalse(TEXT("A heartbeat cannot act after primary credential revocation"),
		TsRepWireCompat::IsServerSessionControlFrameForActiveSession(
			Heartbeat.GetData(), Heartbeat.GetDataSize(), 0, Marker));

	for (SIZE_T TruncatedBytes = 0;
		TruncatedBytes < TsRepWireCompat::ServerSessionControlFrameBytes;
		++TruncatedBytes)
	{
		TestFalse(FString::Printf(TEXT("A %llu-byte control frame is rejected"), TruncatedBytes),
			TsRepWireCompat::ParseServerSessionControlFrame(
				Heartbeat.GetData(), TruncatedBytes, Marker, ParsedSession));
	}
	TArray<uint8> Extended;
	Extended.Append(Heartbeat.GetBuffer(), Heartbeat.GetDataSize());
	Extended.Add(0x55);
	TestFalse(TEXT("A control frame with trailing bytes is rejected"),
		TsRepWireCompat::ParseServerSessionControlFrame(
			Extended.GetData(), Extended.Num(), Marker, ParsedSession));

	FTsRepWriter WatermarkMismatch;
	WatermarkMismatch << static_cast<uint8>(ServerMarker_WatermarkMismatch);
	WatermarkMismatch << ActiveSession;
	TestTrue(TEXT("An exact watermark-mismatch control frame parses"),
		TsRepWireCompat::ParseServerSessionControlFrame(
			WatermarkMismatch.GetData(), WatermarkMismatch.GetDataSize(), Marker, ParsedSession));

	FTsRepWriter ZeroSession;
	ZeroSession << static_cast<uint8>(Msg_Heartbeat);
	ZeroSession << static_cast<uint64>(0);
	TestFalse(TEXT("A zero-session control frame is rejected"),
		TsRepWireCompat::ParseServerSessionControlFrame(
			ZeroSession.GetData(), ZeroSession.GetDataSize(), Marker, ParsedSession));
	TArray<uint8> UnknownMarker;
	UnknownMarker.Append(Heartbeat.GetBuffer(), Heartbeat.GetDataSize());
	UnknownMarker[0] = 0x7F;
	TestFalse(TEXT("An unknown control marker is rejected"),
		TsRepWireCompat::ParseServerSessionControlFrame(
			UnknownMarker.GetData(), UnknownMarker.Num(), Marker, ParsedSession));

	TestTrue(TEXT("Replay keeps accepting legacy sessionless packet data"),
		TsRepWireCompat::IsDataPacketSessionAccepted(true, false, 0, 0));
	TestFalse(TEXT("Live packet data cannot be sessionless"),
		TsRepWireCompat::IsDataPacketSessionAccepted(false, false, 0, ActiveSession));
	TestFalse(TEXT("Live packet data cannot use a predecessor session"),
		TsRepWireCompat::IsDataPacketSessionAccepted(
			false, true, ActiveSession - 1, ActiveSession));
	TestTrue(TEXT("Live packet data accepts the exact active session"),
		TsRepWireCompat::IsDataPacketSessionAccepted(
			false, true, ActiveSession, ActiveSession));
	TestFalse(TEXT("A full packet header without a bunch is not receive success"),
		TsRepWireCompat::IsFullPacketReceiveAccepted(false, false));
	TestFalse(TEXT("A desynchronized full packet is not receive success"),
		TsRepWireCompat::IsFullPacketReceiveAccepted(true, true));
	TestTrue(TEXT("A full packet with a parsed bunch is receive success"),
		TsRepWireCompat::IsFullPacketReceiveAccepted(true, false));
	TestFalse(TEXT("Accepted recovery cannot commit after credential revocation"),
		TsRepWireCompat::CanCommitReceiveRecovery(7, 8, 0));
	TestFalse(TEXT("Accepted recovery cannot commit into a successor generation"),
		TsRepWireCompat::CanCommitReceiveRecovery(7, 8, ActiveSession));
	TestTrue(TEXT("Accepted recovery commits only in the unchanged active generation"),
		TsRepWireCompat::CanCommitReceiveRecovery(7, 7, ActiveSession));
	TestFalse(TEXT("A deferred client-session action cannot execute without an accepted generation"),
		TsRepWireCompat::CanExecuteDeferredClientSessionAction(0, 7, ActiveSession));
	TestFalse(TEXT("A deferred client-session action cannot execute after credential revocation"),
		TsRepWireCompat::CanExecuteDeferredClientSessionAction(7, 7, 0));
	TestFalse(TEXT("A deferred client-session action cannot execute in a successor generation"),
		TsRepWireCompat::CanExecuteDeferredClientSessionAction(7, 8, ActiveSession));
	TestTrue(TEXT("A deferred client-session action executes only in its unchanged active generation"),
		TsRepWireCompat::CanExecuteDeferredClientSessionAction(7, 7, ActiveSession));
	TestTrue(TEXT("A live deferred payload stays in its admitted generation"),
		TsRepWireCompat::IsDeferredClientPayloadGenerationAccepted(
			false, 7, 7, ActiveSession));
	TestFalse(TEXT("A live deferred payload cannot cross a reconnect generation"),
		TsRepWireCompat::IsDeferredClientPayloadGenerationAccepted(
			false, 7, 8, ActiveSession));
	TestTrue(TEXT("A session-less replay retry stays in its replay generation"),
		TsRepWireCompat::IsDeferredClientPayloadGenerationAccepted(
			true, 0, 0, 0));
	TestFalse(TEXT("A replay retry cannot cross into a newly-proven live session"),
		TsRepWireCompat::IsDeferredClientPayloadGenerationAccepted(
			true, 0, 1, ActiveSession));
	TestTrue(TEXT("A live deferred payload requires its exact admitted wire session"),
		TsRepWireCompat::IsDeferredClientPayloadSessionAccepted(
			false, 7, 7, ActiveSession, ActiveSession));
	TestFalse(TEXT("A live deferred payload cannot execute in another active wire session"),
		TsRepWireCompat::IsDeferredClientPayloadSessionAccepted(
			false, 7, 7, ActiveSession, ActiveSession + 1));
	TestTrue(TEXT("Replay work is accepted only while both expected and active sessions are zero"),
		TsRepWireCompat::IsDeferredClientPayloadSessionAccepted(
			true, 7, 7, 0, 0));
	TestFalse(TEXT("Replay work cannot execute after a live session becomes active"),
		TsRepWireCompat::IsDeferredClientPayloadSessionAccepted(
			true, 7, 7, 0, ActiveSession));
	TestFalse(TEXT("A stale generation cannot commit an incompatible-server kick"),
		TsRepWireCompat::CanCommitDeferredIncompatibleKick(7, 8, ActiveSession, false));
	TestFalse(TEXT("A committed incompatible-server kick cannot be committed twice"),
		TsRepWireCompat::CanCommitDeferredIncompatibleKick(7, 7, ActiveSession, true));
	TestTrue(TEXT("The unchanged active generation may commit its first incompatible-server kick"),
		TsRepWireCompat::CanCommitDeferredIncompatibleKick(7, 7, ActiveSession, false));
	TestFalse(TEXT("An active-session kick cannot commit before endpoint proof"),
		TsRepWireCompat::CanCommitDeferredIncompatibleKick(0, 0, 0, false, true));
	TestTrue(TEXT("The current primary generation may commit a sessionless bootstrap kick"),
		TsRepWireCompat::CanCommitDeferredIncompatibleKick(0, 0, 0, false, false));
	TestFalse(TEXT("A stale primary generation cannot commit a sessionless bootstrap kick"),
		TsRepWireCompat::CanCommitDeferredIncompatibleKick(0, 1, 0, false, false));
	TestTrue(TEXT("A live buffered payload accepts its exact active session"),
		TsRepWireCompat::IsBufferedPayloadSessionAccepted(
			false, ActiveSession, ActiveSession));
	TestFalse(TEXT("A live buffered payload cannot be relabeled into a successor session"),
		TsRepWireCompat::IsBufferedPayloadSessionAccepted(
			false, ActiveSession, ActiveSession + 1));
	TestFalse(TEXT("A live buffered payload cannot use the zero pending epoch"),
		TsRepWireCompat::IsBufferedPayloadSessionAccepted(false, 0, 0));
	TestTrue(TEXT("Replay explicitly accepts only a sessionless buffered payload"),
		TsRepWireCompat::IsBufferedPayloadSessionAccepted(true, 0, ActiveSession));
	TestFalse(TEXT("Replay rejects live-session buffered payloads"),
		TsRepWireCompat::IsBufferedPayloadSessionAccepted(
			true, ActiveSession, ActiveSession));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_WireSession_DividedIsolation,
	"RepMultiThreads.WireCompat.WireSession.DividedIsolation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_WireSession_DividedIsolation::RunTest(const FString&)
{
	constexpr uint64 StaleSession = 1000;
	constexpr uint64 ActiveSession = 1001;
	constexpr uint16 DividedId = 9;
	uint8 First[] = { 0x11, 0x22 };
	uint8 Second[] = { 0x33 };

	FTsRepDividedPacketManager Manager;
	Manager.ResetForSession(StaleSession);
	TestTrue(TEXT("A predecessor session can begin a partial packet before revocation"),
		Manager.Add(StaleSession, true, DividedId, 0, 2,
			First, sizeof(First), 0, false));
	Manager.ResetForSession(ActiveSession);
	TestFalse(TEXT("The predecessor tail is rejected after the session reset"),
		Manager.Add(StaleSession, true, DividedId, 1, 2,
			Second, sizeof(Second), 0, false));
	TestTrue(TEXT("The new session may receive its tail first"),
		Manager.Add(ActiveSession, true, DividedId, 1, 2,
			Second, sizeof(Second), 0, false));

	FTsRepWriter Reassembled;
	uint16 ReassembledId = 0;
	TestEqual(TEXT("The new tail cannot complete using the purged predecessor head"),
		Manager.GetValidPacket(Reassembled, ReassembledId), static_cast<SIZE_T>(0));
	TestTrue(TEXT("The new session head is accepted"),
		Manager.Add(ActiveSession, true, DividedId, 0, 2,
			First, sizeof(First), 0, false));
	TestTrue(TEXT("A complete active-session packet is reassembled"),
		Manager.GetValidPacket(Reassembled, ReassembledId) > 0);
	TestEqual(TEXT("The reassembled divided id is preserved"), ReassembledId, DividedId);

	FTsRepReader_BunchData Reader(Reassembled.GetData(), Reassembled.GetDataSize());
	ETsRepPacketKind PacketKind = ETsRepPacketKind::Divided;
	uint64 ParsedSession = 0;
	bool bHasSession = false;
	uint16 ParsedDividedId = 0;
	uint8 Position = 0;
	uint8 Count = 0;
	uint16 CRC16 = 0;
	bool bHasCRC = false;
	Reader.ExtractPacketHeader(
		PacketKind, ParsedSession, bHasSession, ParsedDividedId,
		Position, Count, CRC16, bHasCRC);
	TestTrue(TEXT("Reassembly emits a full packet"), PacketKind == ETsRepPacketKind::Full);
	TestTrue(TEXT("Reassembly preserves the wire-session flag"), bHasSession);
	TestEqual(TEXT("Reassembly preserves the wire-session id"), ParsedSession, ActiveSession);
	const uint8 ExpectedPayload[] = { 0x11, 0x22, 0x33 };
	TestEqual(TEXT("Reassembly payload size is exact"),
		Reader.GetSizeLeft(), static_cast<SIZE_T>(sizeof(ExpectedPayload)));
	TestTrue(TEXT("Reassembly payload order is exact"),
		FMemory::Memcmp(Reader.GetCurrentData(), ExpectedPayload, sizeof(ExpectedPayload)) == 0);

	return true;
}

// A current-vintage client: every group present, every field credited.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ReliabilityReport_FullPayload,
	"RepMultiThreads.WireCompat.ReliabilityReport.FullPayload",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ReliabilityReport_FullPayload::RunTest(const FString&)
{
	const TArray<uint8> Payload = BuildReportPayload(EReportVintage::Full);
	FTsRepReader Reader(Payload.GetData(), Payload.Num());
	const FTsRepClientReliabilityReport Report = TsRepWireCompat::ReadClientReliabilityReport(Reader);

	TestTrue(TEXT("Full payload is valid"), Report.bValid);
	TestTrue(TEXT("Obj-data group present"), Report.bHasObjDataFields);
	TestTrue(TEXT("Loss gauge present"), Report.bHasLossGauge);
	TestFalse(TEXT("Current-vintage sender is not flagged legacy"), Report.IsLegacySender());

	TestEqual(TEXT("GapDelta"), Report.GapDelta, static_cast<uint64>(11));
	TestEqual(TEXT("LargeGapDelta"), Report.LargeGapDelta, static_cast<uint64>(22));
	TestEqual(TEXT("OutOfOrderDelta"), Report.OutOfOrderDelta, static_cast<uint64>(33));
	TestEqual(TEXT("DeadlockDelta"), Report.DeadlockDelta, static_cast<uint64>(44));
	TestEqual(TEXT("ExpectedDelta"), Report.ExpectedDelta, static_cast<uint64>(55));
	TestEqual(TEXT("MissingDelta"), Report.MissingDelta, static_cast<uint64>(66));
	TestEqual(TEXT("ObjResolvedDelta"), Report.ObjResolvedDelta, static_cast<uint64>(77));
	TestEqual(TEXT("ObjStaleDelta"), Report.ObjStaleDelta, static_cast<uint64>(88));
	TestEqual(TEXT("ObjUnresolvedDelta"), Report.ObjUnresolvedDelta, static_cast<uint64>(99));
	TestEqual(TEXT("ObjMaxWaitMs"), Report.ObjMaxWaitMs, static_cast<uint64>(1234));
	TestEqual(TEXT("RealTimeLossPercent"), static_cast<int32>(Report.RealTimeLossPercent), 42);
	TestEqual(TEXT("Payload fully consumed"), static_cast<int32>(Reader.GetSizeLeft()), 0);
	return true;
}

// THE REPORTED BUG. A pre-2026-06-25 client sends only the six core deltas. Before the fix this
// read 8 bytes past the end: ensure + ~1.8s stack walk, reader marked exhausted, and ALL eleven
// fields zeroed, so the six valid deltas were discarded too. The core deltas must survive.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ReliabilityReport_LegacyCoreOnly,
	"RepMultiThreads.WireCompat.ReliabilityReport.LegacyCoreOnly",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ReliabilityReport_LegacyCoreOnly::RunTest(const FString&)
{
	const TArray<uint8> Payload = BuildReportPayload(EReportVintage::CoreOnly);
	TestEqual(TEXT("Legacy payload is exactly the six core deltas"),
		Payload.Num(), static_cast<int32>(TsRepWireCompat::ReliabilityReportCoreBytes));

	FTsRepReader Reader(Payload.GetData(), Payload.Num());
	const FTsRepClientReliabilityReport Report = TsRepWireCompat::ReadClientReliabilityReport(Reader);

	TestTrue(TEXT("Short-but-complete core report is still valid"), Report.bValid);
	TestFalse(TEXT("Obj-data group correctly detected as absent"), Report.bHasObjDataFields);
	TestFalse(TEXT("Loss gauge correctly detected as absent"), Report.bHasLossGauge);
	TestTrue(TEXT("Sender is flagged legacy"), Report.IsLegacySender());

	// The regression this test exists for: these six were being thrown away.
	TestEqual(TEXT("GapDelta survives"), Report.GapDelta, static_cast<uint64>(11));
	TestEqual(TEXT("LargeGapDelta survives"), Report.LargeGapDelta, static_cast<uint64>(22));
	TestEqual(TEXT("OutOfOrderDelta survives"), Report.OutOfOrderDelta, static_cast<uint64>(33));
	TestEqual(TEXT("DeadlockDelta survives"), Report.DeadlockDelta, static_cast<uint64>(44));
	TestEqual(TEXT("ExpectedDelta survives"), Report.ExpectedDelta, static_cast<uint64>(55));
	TestEqual(TEXT("MissingDelta survives"), Report.MissingDelta, static_cast<uint64>(66));

	// Absent fields read as zero, never as garbage from past the buffer end.
	TestEqual(TEXT("Absent ObjResolvedDelta is zero"), Report.ObjResolvedDelta, static_cast<uint64>(0));
	TestEqual(TEXT("Absent ObjMaxWaitMs is zero"), Report.ObjMaxWaitMs, static_cast<uint64>(0));
	TestEqual(TEXT("Absent gauge is zero"), static_cast<int32>(Report.RealTimeLossPercent), 0);
	TestEqual(TEXT("Reader stopped exactly at the end"), static_cast<int32>(Reader.GetSizeLeft()), 0);
	return true;
}

// The intermediate vintage: obj-data appended but not yet the gauge. Confirms the groups are
// gated independently rather than all-or-nothing.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ReliabilityReport_LegacyMissingGaugeOnly,
	"RepMultiThreads.WireCompat.ReliabilityReport.LegacyMissingGaugeOnly",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ReliabilityReport_LegacyMissingGaugeOnly::RunTest(const FString&)
{
	const TArray<uint8> Payload = BuildReportPayload(EReportVintage::CorePlusObjData);
	FTsRepReader Reader(Payload.GetData(), Payload.Num());
	const FTsRepClientReliabilityReport Report = TsRepWireCompat::ReadClientReliabilityReport(Reader);

	TestTrue(TEXT("Report is valid"), Report.bValid);
	TestTrue(TEXT("Obj-data group present"), Report.bHasObjDataFields);
	TestFalse(TEXT("Loss gauge absent"), Report.bHasLossGauge);
	TestTrue(TEXT("Sender is flagged legacy"), Report.IsLegacySender());
	TestEqual(TEXT("Obj-data still credited"), Report.ObjUnresolvedDelta, static_cast<uint64>(99));
	TestEqual(TEXT("Absent gauge is zero"), static_cast<int32>(Report.RealTimeLossPercent), 0);
	TestEqual(TEXT("Reader stopped exactly at the end"), static_cast<int32>(Reader.GetSizeLeft()), 0);
	return true;
}

// Truncated / corrupt payloads (not a version difference; no client ever sent fewer than six
// deltas). These must be discarded wholesale rather than partially parsed, and must not read OOB.
// Sweeps every length below the core-group size, including 0 and a byte mid-field.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ReliabilityReport_TruncatedIsDiscarded,
	"RepMultiThreads.WireCompat.ReliabilityReport.TruncatedIsDiscarded",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ReliabilityReport_TruncatedIsDiscarded::RunTest(const FString&)
{
	const TArray<uint8> FullCore = BuildReportPayload(EReportVintage::CoreOnly);
	for (int32 Length = 0; Length < FullCore.Num(); ++Length)
	{
		FTsRepReader Reader(FullCore.GetData(), Length);
		const FTsRepClientReliabilityReport Report = TsRepWireCompat::ReadClientReliabilityReport(Reader);
		TestFalse(*FString::Printf(TEXT("%d-byte payload is rejected"), Length), Report.bValid);
		TestEqual(*FString::Printf(TEXT("%d-byte payload credits nothing"), Length),
			Report.GapDelta, static_cast<uint64>(0));
	}

	// One byte past the core group: valid core, no optional groups, no OOB read.
	FTsRepReader ExactReader(FullCore.GetData(), FullCore.Num());
	TestTrue(TEXT("Exactly-core-sized payload is accepted"),
		TsRepWireCompat::ReadClientReliabilityReport(ExactReader).bValid);
	return true;
}

// A partial obj-data group (e.g. a truncated datagram that cut mid-group) must be treated as
// absent rather than half-read. Guards against a future refactor that checks the fields one at a
// time instead of gating the group as a unit.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ReliabilityReport_PartialOptionalGroup,
	"RepMultiThreads.WireCompat.ReliabilityReport.PartialOptionalGroup",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ReliabilityReport_PartialOptionalGroup::RunTest(const FString&)
{
	const TArray<uint8> Full = BuildReportPayload(EReportVintage::CorePlusObjData);
	for (int32 PartialTailBytes = 1;
		PartialTailBytes < static_cast<int32>(TsRepWireCompat::ReliabilityReportObjDataBytes);
		++PartialTailBytes)
	{
		const int32 PartialLength = static_cast<int32>(
			TsRepWireCompat::ReliabilityReportCoreBytes) + PartialTailBytes;
		FTsRepReader Reader(Full.GetData(), PartialLength);
		const FTsRepClientReliabilityReport Report =
			TsRepWireCompat::ReadClientReliabilityReport(Reader);

		const FString Prefix = FString::Printf(TEXT("%d-byte optional tail"), PartialTailBytes);
		TestTrue(*(Prefix + TEXT(" keeps the core valid")), Report.bValid);
		TestFalse(*(Prefix + TEXT(" is not a complete obj-data group")), Report.bHasObjDataFields);
		TestFalse(*(Prefix + TEXT(" is not reinterpreted as the later gauge")), Report.bHasLossGauge);
		TestEqual(*(Prefix + TEXT(" credits no obj-data value")),
			Report.ObjResolvedDelta, static_cast<uint64>(0));
		TestEqual(*(Prefix + TEXT(" credits no gauge")),
			static_cast<int32>(Report.RealTimeLossPercent), 0);
		TestFalse(*(Prefix + TEXT(" does not read out of bounds")), Reader.HasReadError());
	}
	return true;
}

// ------------------------------------------------------------------------------------------------
// Fixed object-specific prefix layout.
// ------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ObjectPrefix_UniversalReplicationCVarSkew,
	"RepMultiThreads.WireCompat.ObjectPrefix.UniversalReplicationCVarSkew",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ObjectPrefix_UniversalReplicationCVarSkew::RunTest(const FString&)
{
	const bool bOriginalUniversalReplication = GIsObjectUniversalReplicationEnabled;
	FNetworkGUID SourceGuid;
	SourceGuid.ObjectId = 42;

	GIsObjectUniversalReplicationEnabled = false;
	FTsRepWriter_ServerSideData DisabledWriter(5001, SourceGuid);
	TestEqual(TEXT("Disabled behavior still reserves the source-DS field"),
		DisabledWriter.GetDataSize(),
		static_cast<SIZE_T>(sizeof(uint16) + sizeof(uint8)));
	TestTrue(TEXT("The compact GUID tier is independent of the sender CVar"),
		DisabledWriter.Is1ByteNetGUID());

	GIsObjectUniversalReplicationEnabled = true;
	uint16 FromDSPort = 9999;
	FNetworkGUID DecodedGuid;
	FTsRepReader_ServerSideData EnabledReader(
		DisabledWriter.GetBuffer(), DisabledWriter.GetDataSize());
	EnabledReader.ExtractData1B(FromDSPort, DecodedGuid);
	TestFalse(TEXT("Disabled sender to enabled receiver remains aligned"), EnabledReader.HasReadError());
	TestEqual(TEXT("Disabled behavior writes a zero source-DS value"), FromDSPort, static_cast<uint16>(0));
	TestTrue(TEXT("The following compact GUID survives sender/receiver CVar skew"),
		DecodedGuid.ObjectId == static_cast<NETWORK_GUID_TYPE_OVERRIDE>(42));
	TestEqual(TEXT("The fixed prefix is consumed exactly"), EnabledReader.GetSizeLeft(), static_cast<SIZE_T>(0));

	FTsRepWriter_ServerSideData EnabledWriter(5001, SourceGuid);
	GIsObjectUniversalReplicationEnabled = false;
	FromDSPort = 9999;
	DecodedGuid = FNetworkGUID();
	FTsRepReader_ServerSideData DisabledReader(
		EnabledWriter.GetBuffer(), EnabledWriter.GetDataSize());
	DisabledReader.ExtractData1B(FromDSPort, DecodedGuid);
	TestFalse(TEXT("Enabled sender to disabled receiver remains aligned"), DisabledReader.HasReadError());
	TestEqual(TEXT("Disabled receiver suppresses source-DS semantics"), FromDSPort, static_cast<uint16>(0));
	TestTrue(TEXT("The compact GUID remains intact in the opposite skew"),
		DecodedGuid.ObjectId == static_cast<NETWORK_GUID_TYPE_OVERRIDE>(42));
	TestEqual(TEXT("The opposite skew consumes the fixed prefix exactly"),
		DisabledReader.GetSizeLeft(), static_cast<SIZE_T>(0));

	GIsObjectUniversalReplicationEnabled = bOriginalUniversalReplication;
	return true;
}

// ------------------------------------------------------------------------------------------------
// Lord router dispatch classification.
// ------------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_LegitimateKinds,
	"RepMultiThreads.WireCompat.RouterDispatch.LegitimateKinds",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_LegitimateKinds::RunTest(const FString&)
{
	TestTrue(TEXT("SlaveHeartbeat routes to slave handler"),
		Classify(RouterMsg_SlaveHeartbeat) == TsRepWireCompat::ERouterDispatch::SlaveMessage);
	TestTrue(TEXT("SlaveUniversalData routes to slave handler"),
		Classify(RouterMsg_SlaveUniversalData) == TsRepWireCompat::ERouterDispatch::SlaveMessage);
	TestTrue(TEXT("SlaveUniversalDataBatch routes to slave handler"),
		Classify(RouterMsg_SlaveUniversalDataBatch) == TsRepWireCompat::ERouterDispatch::SlaveMessage);
	TestTrue(TEXT("ClientHeartbeat routes to client handler"),
		Classify(RouterMsg_ClientHeartbeat) == TsRepWireCompat::ERouterDispatch::ClientMessage);
	TestTrue(TEXT("ClientMessage routes to client handler"),
		Classify(RouterMsg_ClientMessage) == TsRepWireCompat::ERouterDispatch::ClientMessage);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_SlaveSourcePolicy,
	"RepMultiThreads.WireCompat.RouterDispatch.SlaveSourcePolicy",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_SlaveSourcePolicy::RunTest(const FString&)
{
	TestTrue(TEXT("The exact local slave endpoint is accepted"),
		TsRepWireCompat::IsAllowedSlaveSource(FIPv4Address::InternalLoopback.Value));
	TestFalse(TEXT("Another address in 127/8 is not accepted"),
		TsRepWireCompat::IsAllowedSlaveSource(FIPv4Address(127, 0, 0, 2).Value));
	TestFalse(TEXT("A private-network peer is not accepted"),
		TsRepWireCompat::IsAllowedSlaveSource(FIPv4Address(192, 168, 1, 20).Value));
	TestFalse(TEXT("A public peer is not accepted"),
		TsRepWireCompat::IsAllowedSlaveSource(FIPv4Address(8, 8, 8, 8).Value));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_ClientHeartbeatValidation,
	"RepMultiThreads.WireCompat.RouterDispatch.ClientHeartbeatValidation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_ClientHeartbeatValidation::RunTest(const FString&)
{
	TsRepWireCompat::FValidatedClientDatagram Validated;
	const TArray<uint8> Heartbeat = BuildClientDatagram(RouterMsg_ClientHeartbeat);
	TestTrue(TEXT("An exact session-stamped heartbeat is accepted"),
		TsRepWireCompat::ValidateClientDatagram(
			Heartbeat.GetData(), Heartbeat.Num(), true, Validated));
	TestEqual(TEXT("Heartbeat target DS is returned"), Validated.DSPort, static_cast<uint16>(1001));
	TestEqual(TEXT("Heartbeat server port is returned"), Validated.ServerPort, static_cast<uint16>(7777));
	TestFalse(TEXT("Heartbeat has no CRC trailer"), Validated.bHasCRC);
	TestTrue(TEXT("Heartbeat carries a wire session"), Validated.bHasWireSession);
	TestEqual(TEXT("Heartbeat wire session is returned"),
		Validated.WireSessionId, static_cast<uint64>(0x123456789ABCDEF0ull));

	const TArray<uint8> FlaggedHeartbeat = BuildClientDatagram(
		RouterMsg_ClientHeartbeat, true, Msg_HandShake, true);
	TestTrue(TEXT("A flagged heartbeat with its trailer is accepted"),
		TsRepWireCompat::ValidateClientDatagram(
			FlaggedHeartbeat.GetData(), FlaggedHeartbeat.Num(), true, Validated));
	TestTrue(TEXT("The CRC flag is reported without verifying policy in the router"), Validated.bHasCRC);

	TArray<uint8> SessionlessHeartbeat = Heartbeat;
	SessionlessHeartbeat.RemoveAt(1, static_cast<int32>(sizeof(uint64)), EAllowShrinking::No);
	SessionlessHeartbeat[0] &= ~TSREP_ROUTERMSG_HAS_WIRE_SESSION_FLAG;
	TestFalse(TEXT("A session-less heartbeat is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			SessionlessHeartbeat.GetData(), SessionlessHeartbeat.Num(), true, Validated));

	for (int32 Length = 0; Length < Heartbeat.Num(); ++Length)
	{
		TestFalse(*FString::Printf(TEXT("A %d-byte heartbeat is rejected"), Length),
			TsRepWireCompat::ValidateClientDatagram(
				Heartbeat.GetData(), Length, true, Validated));
	}

	TArray<uint8> MissingTrailer = FlaggedHeartbeat;
	MissingTrailer.SetNum(MissingTrailer.Num() - static_cast<int32>(sizeof(uint16)), EAllowShrinking::No);
	TestFalse(TEXT("A CRC flag without its trailer is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			MissingTrailer.GetData(), MissingTrailer.Num(), true, Validated));

	TArray<uint8> TrailingHeartbeat = Heartbeat;
	TrailingHeartbeat.Add(0);
	TestFalse(TEXT("Unexpected heartbeat body bytes are rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			TrailingHeartbeat.GetData(), TrailingHeartbeat.Num(), true, Validated));

	const TArray<uint8> ZeroDSPort = BuildClientDatagram(
		RouterMsg_ClientHeartbeat, true, Msg_HandShake, false,
		ETsRPCReliability::Unreliable, 0, 7777);
	const TArray<uint8> ZeroServerPort = BuildClientDatagram(
		RouterMsg_ClientHeartbeat, true, Msg_HandShake, false,
		ETsRPCReliability::Unreliable, 1001, 0);
	TestFalse(TEXT("A zero heartbeat target is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			ZeroDSPort.GetData(), ZeroDSPort.Num(), true, Validated));
	TestFalse(TEXT("A zero heartbeat server port is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			ZeroServerPort.GetData(), ZeroServerPort.Num(), true, Validated));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_ClientMessageValidation,
	"RepMultiThreads.WireCompat.RouterDispatch.ClientMessageValidation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_ClientMessageValidation::RunTest(const FString&)
{
	TsRepWireCompat::FValidatedClientDatagram Validated;
	TestTrue(TEXT("An unknown client may send Msg_Port to establish its secondary channel"),
		TsRepWireCompat::CanDispatchClientMessage(Msg_Port, false, false, false, false, false));
	TestFalse(TEXT("An unsolicited Msg_HandShake from an unknown client is rejected"),
		TsRepWireCompat::CanDispatchClientMessage(Msg_HandShake, false, false, false, true, false));
	TestTrue(TEXT("A challenge-bearing endpoint may prove ownership before it is added"),
		TsRepWireCompat::CanDispatchClientMessage(Msg_HandShake, false, false, true, true, false));
	TestFalse(TEXT("A known identity cannot handshake from a different unchallenged endpoint"),
		TsRepWireCompat::CanDispatchClientMessage(Msg_HandShake, true, false, false, true, false));
	TestTrue(TEXT("An already-added exact endpoint may complete Msg_HandShake"),
		TsRepWireCompat::CanDispatchClientMessage(Msg_HandShake, true, true, false, true, true));
	TestFalse(TEXT("A known identity cannot send RPC from a different endpoint"),
		TsRepWireCompat::CanDispatchClientMessage(Msg_ObjServerRPC, true, false, false, true, false));
	TestTrue(TEXT("A known exact endpoint may send a structurally validated RPC"),
		TsRepWireCompat::CanDispatchClientMessage(Msg_ObjServerRPC, true, true, false, true, true));
	TestFalse(TEXT("A pending handshake challenge never authorizes unknown-client RPC traffic"),
		TsRepWireCompat::CanDispatchClientMessage(Msg_ObjServerRPC, false, false, true, true, false));
	TestFalse(TEXT("A pending handshake challenge never authorizes wrong-endpoint RPC traffic"),
		TsRepWireCompat::CanDispatchClientMessage(Msg_ObjServerRPC, true, false, true, true, false));
	const EClientSendMessageType EstablishedClientTypes[] = {
		Msg_ObjSpecifyAck,
		Msg_PlayerSpecifyAck,
		Msg_GlobalAck,
		Msg_ClientRPCAck,
		Msg_ObjClientRPCAck,
		Msg_ObjNetMulticastRPCAck,
		Msg_ObjServerRPCAck,
		Msg_ObjSimulatedMulticastRPCAck,
		Msg_NetGUIDAck,
		Msg_NetGUIDNotAck,
		Msg_RawDataPacketIDMissingCheck,
		Msg_ServerRPC,
		Msg_ObjServerRPC,
		Msg_DividedPacketIDMissing,
		Msg_DividedPacketIDAcked,
		Msg_ClientReliabilityReport,
	};
	for (const EClientSendMessageType MessageType : EstablishedClientTypes)
	{
		TestFalse(
			*FString::Printf(TEXT("An unknown client cannot dispatch inner kind %u"), static_cast<uint8>(MessageType)),
			TsRepWireCompat::CanDispatchClientMessage(MessageType, false, false, false));
	}
	const TArray<uint8> WatermarkedHandshake = BuildClientDatagram(RouterMsg_ClientMessage);
	TestTrue(TEXT("A watermarked handshake is accepted"),
		TsRepWireCompat::ValidateClientDatagram(
			WatermarkedHandshake.GetData(), WatermarkedHandshake.Num(), true, Validated));
	TestEqual(TEXT("Client-message target DS is returned"), Validated.DSPort, static_cast<uint16>(1001));
	TestTrue(TEXT("Inner handshake type is returned"), Validated.ClientMessageType == Msg_HandShake);
	TestTrue(TEXT("Handshake carries its prospective wire session"), Validated.bHasWireSession);
	TArray<uint8> SessionlessHandshake = WatermarkedHandshake;
	SessionlessHandshake.RemoveAt(1, static_cast<int32>(sizeof(uint64)), EAllowShrinking::No);
	SessionlessHandshake[0] &= ~TSREP_ROUTERMSG_HAS_WIRE_SESSION_FLAG;
	TestFalse(TEXT("A session-less challenge proof is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			SessionlessHandshake.GetData(), SessionlessHandshake.Num(), true, Validated));
	for (int32 Length = 0; Length < WatermarkedHandshake.Num(); ++Length)
	{
		TestFalse(*FString::Printf(TEXT("A %d-byte watermarked client message is rejected"), Length),
			TsRepWireCompat::ValidateClientDatagram(
				WatermarkedHandshake.GetData(), Length, true, Validated));
	}

	const TArray<uint8> ZeroWatermarkHandshake = BuildClientDatagram(
		RouterMsg_ClientMessage, false, Msg_HandShake);
	TestTrue(TEXT("A zero-valued watermark is accepted when watermark behavior is off"),
		TsRepWireCompat::ValidateClientDatagram(
			ZeroWatermarkHandshake.GetData(), ZeroWatermarkHandshake.Num(), false, Validated));
	TestTrue(TEXT("Watermark behavior skew does not change the fixed client-message layout"),
		TsRepWireCompat::ValidateClientDatagram(
			ZeroWatermarkHandshake.GetData(), ZeroWatermarkHandshake.Num(), true, Validated));
	TestTrue(TEXT("A populated watermark remains structurally valid when behavior is off"),
		TsRepWireCompat::ValidateClientDatagram(
			WatermarkedHandshake.GetData(), WatermarkedHandshake.Num(), false, Validated));

	TArray<uint8> MissingWatermark = WatermarkedHandshake;
	const int32 WatermarkOffset = static_cast<int32>(sizeof(uint8) + sizeof(uint64) + sizeof(uint16));
	MissingWatermark.RemoveAt(WatermarkOffset, static_cast<int32>(sizeof(uint8)), EAllowShrinking::No);
	TestFalse(TEXT("A client-message frame missing the fixed watermark byte is rejected with behavior on"),
		TsRepWireCompat::ValidateClientDatagram(
			MissingWatermark.GetData(), MissingWatermark.Num(), true, Validated));
	TestFalse(TEXT("A client-message frame missing the fixed watermark byte is rejected with behavior off"),
		TsRepWireCompat::ValidateClientDatagram(
			MissingWatermark.GetData(), MissingWatermark.Num(), false, Validated));

	const EClientSendMessageType FixedTypes[] = {
		Msg_Port,
		Msg_RawDataPacketIDMissingCheck,
		Msg_DividedPacketIDMissing,
		Msg_DividedPacketIDAcked,
		Msg_ClientReliabilityReport,
		Msg_ObjSpecifyAck,
		Msg_GlobalAck,
		Msg_PlayerSpecifyAck,
		Msg_NetGUIDAck,
		Msg_NetGUIDNotAck,
	};
	for (const EClientSendMessageType MessageType : FixedTypes)
	{
		const TArray<uint8> Valid = BuildClientDatagram(
			RouterMsg_ClientMessage, true, MessageType);
		const FString Prefix = FString::Printf(TEXT("inner kind %d"), static_cast<int32>(MessageType));
		TestTrue(*(Prefix + TEXT(" accepts its exact minimum")),
			TsRepWireCompat::ValidateClientDatagram(
				Valid.GetData(), Valid.Num(), true, Validated));

		TArray<uint8> Truncated = Valid;
		Truncated.SetNum(Truncated.Num() - 1, EAllowShrinking::No);
		TestFalse(*(Prefix + TEXT(" rejects one byte below its minimum")),
			TsRepWireCompat::ValidateClientDatagram(
				Truncated.GetData(), Truncated.Num(), true, Validated));
	}
	const TArray<uint8> ValidPort = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_Port);
	TestTrue(TEXT("A current Msg_Port protocol declaration is accepted"),
		TsRepWireCompat::ValidateClientDatagram(
			ValidPort.GetData(), ValidPort.Num(), true, Validated));
	TestEqual(TEXT("Msg_Port validation exposes the protocol version"),
		Validated.ProtocolVersion, TsRepWireCompat::TsRepProtocolVersion);
	TestEqual(TEXT("Msg_Port validation exposes the feature bits"),
		Validated.FeatureBits, TsRepWireCompat::TsRepRequiredFeatureBitsV3);

	TArray<uint8> LegacyPort = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_Port);
	LegacyPort.SetNum(
		LegacyPort.Num() - static_cast<int32>(
			sizeof(FGuid) + sizeof(uint32) + sizeof(uint64)),
		EAllowShrinking::No);
	TestFalse(TEXT("A legacy Msg_Port without the bootstrap credential is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			LegacyPort.GetData(), LegacyPort.Num(), true, Validated));
	TArray<uint8> PreProtocolPort = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_Port);
	PreProtocolPort.SetNum(
		PreProtocolPort.Num() - static_cast<int32>(sizeof(uint32) + sizeof(uint64)),
		EAllowShrinking::No);
	TestFalse(TEXT("A pre-protocol Msg_Port with only the bootstrap credential is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			PreProtocolPort.GetData(), PreProtocolPort.Num(), true, Validated));
	TArray<uint8> WrongProtocolPort = ValidPort;
	const uint32 WrongProtocolVersion = TsRepWireCompat::GetMaximumCompatibleProtocolVersion(
		TsRepWireCompat::TsRepDefaultProtocolCompatibilityWindow) + 1;
	FMemory::Memcpy(
		WrongProtocolPort.GetData() + WrongProtocolPort.Num() - sizeof(uint64) - sizeof(uint32),
		&WrongProtocolVersion,
		sizeof(WrongProtocolVersion));
	TestFalse(TEXT("A Msg_Port with the wrong protocol version is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			WrongProtocolPort.GetData(), WrongProtocolPort.Num(), true, Validated));
	TArray<uint8> V2ClaimingOpaqueIdentityPort = ValidPort;
	const uint32 V2ProtocolVersion = TsRepWireCompat::TsRepOpaqueIdentityMinimumProtocolVersion - 1;
	FMemory::Memcpy(
		V2ClaimingOpaqueIdentityPort.GetData() +
			V2ClaimingOpaqueIdentityPort.Num() - sizeof(uint64) - sizeof(uint32),
		&V2ProtocolVersion,
		sizeof(V2ProtocolVersion));
	TestFalse(TEXT("A v2 revision that advertises the opaque-identity bit is rejected (T05)"),
		TsRepWireCompat::ValidateClientDatagram(
			V2ClaimingOpaqueIdentityPort.GetData(), V2ClaimingOpaqueIdentityPort.Num(), true, Validated));
	TArray<uint8> NextProtocolPort = ValidPort;
	const uint32 NextProtocolVersion = TsRepWireCompat::TsRepProtocolVersion + 1;
	FMemory::Memcpy(
		NextProtocolPort.GetData() + NextProtocolPort.Num() - sizeof(uint64) - sizeof(uint32),
		&NextProtocolVersion,
		sizeof(NextProtocolVersion));
	TestFalse(TEXT("A one-revision newer Msg_Port with current capabilities is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			NextProtocolPort.GetData(), NextProtocolPort.Num(), true, Validated));
	TArray<uint8> TooOldProtocolPort = ValidPort;
	const uint32 TooOldProtocolVersion = TsRepWireCompat::GetMinimumCompatibleProtocolVersion(
		TsRepWireCompat::TsRepDefaultProtocolCompatibilityWindow) - 2;
	FMemory::Memcpy(
		TooOldProtocolPort.GetData() + TooOldProtocolPort.Num() - sizeof(uint64) - sizeof(uint32),
		&TooOldProtocolVersion,
		sizeof(TooOldProtocolVersion));
	TestFalse(TEXT("A protocol two revisions older is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			TooOldProtocolPort.GetData(), TooOldProtocolPort.Num(), true, Validated));
	TArray<uint8> MissingFeaturesPort = ValidPort;
	const uint64 MissingFeatureBits =
		TsRepWireCompat::TsRepRequiredFeatureBits & ~TsRepWireCompat::TsRepFeature_WireSession;
	FMemory::Memcpy(
		MissingFeaturesPort.GetData() + MissingFeaturesPort.Num() - sizeof(uint64),
		&MissingFeatureBits,
		sizeof(MissingFeatureBits));
	TestFalse(TEXT("A Msg_Port missing a required feature is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			MissingFeaturesPort.GetData(), MissingFeaturesPort.Num(), true, Validated));
	TArray<uint8> OptionalFeaturesPort = ValidPort;
	const uint64 OptionalFeatureBits = TsRepWireCompat::TsRepRequiredFeatureBitsV3 | (1ull << 63);
	FMemory::Memcpy(
		OptionalFeaturesPort.GetData() + OptionalFeaturesPort.Num() - sizeof(uint64),
		&OptionalFeatureBits,
		sizeof(OptionalFeatureBits));
	TestTrue(TEXT("A Msg_Port may advertise optional features in addition to the required set"),
		TsRepWireCompat::ValidateClientDatagram(
			OptionalFeaturesPort.GetData(), OptionalFeaturesPort.Num(), true, Validated));
	TArray<uint8> ExtendedPort = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_Port);
	ExtendedPort.Add(0);
	TestFalse(TEXT("A Msg_Port suffix cannot be ignored"),
		TsRepWireCompat::ValidateClientDatagram(
			ExtendedPort.GetData(), ExtendedPort.Num(), true, Validated));

	const TArray<uint8> UnreliableRPC = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_ServerRPC, false,
		ETsRPCReliability::Unreliable);
	const TArray<uint8> ReliableRPC = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_ServerRPC, false,
		ETsRPCReliability::ReliableToAll);
	TestTrue(TEXT("An unreliable RPC needs no reliability id"),
		TsRepWireCompat::ValidateClientDatagram(
			UnreliableRPC.GetData(), UnreliableRPC.Num(), true, Validated));
	TestTrue(TEXT("A reliable RPC with its reliability id is accepted"),
		TsRepWireCompat::ValidateClientDatagram(
			ReliableRPC.GetData(), ReliableRPC.Num(), true, Validated));
	TArray<uint8> MissingReliableId = ReliableRPC;
	MissingReliableId.SetNum(MissingReliableId.Num() - 1, EAllowShrinking::No);
	TestFalse(TEXT("A reliable RPC without its reliability id is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			MissingReliableId.GetData(), MissingReliableId.Num(), true, Validated));

	const uint32 ObjRpcNetGUIDs[] = { 42, 456, 70000 };
	for (const uint32 ObjRpcNetGUID : ObjRpcNetGUIDs)
	{
		const TArray<uint8> ValidObjRPC = BuildClientDatagram(
			RouterMsg_ClientMessage,
			true,
			Msg_ObjServerRPC,
			false,
			ETsRPCReliability::Unreliable,
			1001,
			7777,
			ObjRpcNetGUID);
		const ETsRPCDataType ObjRpcType = FTsRPCTypeHelper_SelectCompactTier(
			TsRPC_ObjServer, ObjRpcNetGUID);
		const int32 CompactObjectIdBytes = FTsRPCTypeHelper_Is1Byte(ObjRpcType)
			? static_cast<int32>(sizeof(uint8))
			: (FTsRPCTypeHelper_Is2Byte(ObjRpcType)
				? static_cast<int32>(sizeof(uint16))
				: static_cast<int32>(sizeof(NETWORK_GUID_TYPE_OVERRIDE)));
		const int32 ObjRpcHeaderBytes = CompactObjectIdBytes + static_cast<int32>(sizeof(uint16));
		const FString TierPrefix = FString::Printf(
			TEXT("ObjServerRPC NetGUID %u"), ObjRpcNetGUID);
		TestTrue(*(TierPrefix + TEXT(" accepts its complete compact object/function header")),
			TsRepWireCompat::ValidateClientDatagram(
				ValidObjRPC.GetData(), ValidObjRPC.Num(), true, Validated));
		for (int32 ChoppedBytes = 1; ChoppedBytes <= ObjRpcHeaderBytes; ++ChoppedBytes)
		{
			TArray<uint8> TruncatedObjRPC = ValidObjRPC;
			TruncatedObjRPC.SetNum(
				TruncatedObjRPC.Num() - ChoppedBytes, EAllowShrinking::No);
			TestFalse(*FString::Printf(
				TEXT("%s rejects its object header truncated by %d byte(s)"),
				*TierPrefix,
				ChoppedBytes),
				TsRepWireCompat::ValidateClientDatagram(
					TruncatedObjRPC.GetData(), TruncatedObjRPC.Num(), true, Validated));
		}
	}

	TArray<uint8> FlaggedMissingAck = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_GlobalAck, true);
	FlaggedMissingAck.RemoveAt(FlaggedMissingAck.Num() - static_cast<int32>(sizeof(uint16)) - 1);
	TestFalse(TEXT("CRC trailer bytes cannot satisfy a missing type-specific field"),
		TsRepWireCompat::ValidateClientDatagram(
			FlaggedMissingAck.GetData(), FlaggedMissingAck.Num(), true, Validated));

	const TArray<uint8> UnknownInnerKind = BuildClientDatagram(
		RouterMsg_ClientMessage, true, static_cast<EClientSendMessageType>(0x7F));
	TestFalse(TEXT("An inner kind with no downstream parser is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			UnknownInnerKind.GetData(), UnknownInnerKind.Num(), true, Validated));
	const TArray<uint8> ZeroTarget = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_HandShake, false,
		ETsRPCReliability::Unreliable, 0, 7777);
	TestFalse(TEXT("A zero client-message target is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			ZeroTarget.GetData(), ZeroTarget.Num(), true, Validated));
	TestEqual(TEXT("Rejected output is reset atomically"), Validated.DSPort, static_cast<uint16>(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ClientHandshake_EndpointBootstrapFrame,
	"RepMultiThreads.WireCompat.ClientHandshake.EndpointBootstrapFrame",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ClientHandshake_EndpointBootstrapFrame::RunTest(const FString&)
{
	using EFrameResult = TsRepWireCompat::EEndpointBootstrapFrameResult;
	constexpr uint64 PlayerId = 0xCB007101D431ull;
	const FGuid Secret(1, 2, 3, 4);
	FTsRepWriter Writer;
	uint64 Magic = TsRepWireCompat::EndpointBootstrapMagic;
	uint8 Version = TsRepWireCompat::EndpointBootstrapVersion;
	uint64 MutablePlayerId = PlayerId;
	FGuid MutableSecret = Secret;
	uint32 ProtocolVersion = TsRepWireCompat::TsRepProtocolVersion;
	uint64 FeatureBits = TsRepWireCompat::TsRepRequiredFeatureBitsV3;
	Writer << Magic;
	Writer << Version;
	Writer << MutablePlayerId;
	Writer << MutableSecret;
	Writer << ProtocolVersion;
	Writer << FeatureBits;
	const TArray<uint8> ValidFrame = CopyWriterBuffer(Writer);

	TsRepWireCompat::FEndpointBootstrapFrame Parsed;
	TestEqual(TEXT("The bootstrap frame has an exact wire size"),
		ValidFrame.Num(), static_cast<int32>(TsRepWireCompat::EndpointBootstrapFrameBytes));
	TestTrue(TEXT("A complete bootstrap frame is accepted"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			ValidFrame.GetData(), ValidFrame.Num(), Parsed) == EFrameResult::Valid);
	TestEqual(TEXT("The bootstrap frame carries the player id"), Parsed.PlayerId, PlayerId);
	TestTrue(TEXT("The bootstrap frame carries the 128-bit credential"), Parsed.Secret == Secret);
	TestEqual(TEXT("The bootstrap frame carries the protocol version"),
		Parsed.ProtocolVersion, TsRepWireCompat::TsRepProtocolVersion);
	TestEqual(TEXT("The bootstrap frame carries the required feature bits"),
		Parsed.FeatureBits, TsRepWireCompat::TsRepRequiredFeatureBitsV3);

	TArray<uint8> Truncated = ValidFrame;
	Truncated.SetNum(Truncated.Num() - 1, EAllowShrinking::No);
	TestTrue(TEXT("A magic-prefixed truncated bootstrap fails closed"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			Truncated.GetData(), Truncated.Num(), Parsed) == EFrameResult::Malformed);
	TArray<uint8> Extended = ValidFrame;
	Extended.Add(0);
	TestTrue(TEXT("A magic-prefixed extended bootstrap fails closed"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			Extended.GetData(), Extended.Num(), Parsed) == EFrameResult::Malformed);
	TArray<uint8> WrongVersion = ValidFrame;
	WrongVersion[sizeof(uint64)] = TsRepWireCompat::EndpointBootstrapRouterPortVersion + 1;
	TestTrue(TEXT("An unsupported bootstrap version is classified as incompatible"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			WrongVersion.GetData(), WrongVersion.Num(), Parsed) == EFrameResult::Incompatible);

	FTsRepWriter LegacyWriter;
	uint8 LegacyVersion = 1;
	LegacyWriter << Magic;
	LegacyWriter << LegacyVersion;
	LegacyWriter << MutablePlayerId;
	LegacyWriter << MutableSecret;
	const TArray<uint8> LegacyFrame = CopyWriterBuffer(LegacyWriter);
	TestTrue(TEXT("The old bootstrap frame is classified as incompatible"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			LegacyFrame.GetData(), LegacyFrame.Num(), Parsed) == EFrameResult::Incompatible);

	TArray<uint8> WrongProtocol = ValidFrame;
	const uint32 WrongProtocolVersion = TsRepWireCompat::GetMaximumCompatibleProtocolVersion(
		TsRepWireCompat::TsRepDefaultProtocolCompatibilityWindow) + 1;
	FMemory::Memcpy(
		WrongProtocol.GetData() + WrongProtocol.Num() - sizeof(uint64) - sizeof(uint32),
		&WrongProtocolVersion,
		sizeof(WrongProtocolVersion));
	TestTrue(TEXT("A bootstrap with the wrong TsRep protocol is classified as incompatible"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			WrongProtocol.GetData(), WrongProtocol.Num(), Parsed) == EFrameResult::Incompatible);

	TArray<uint8> V2Bootstrap = ValidFrame;
	const uint32 V2BootstrapVersion = TsRepWireCompat::TsRepOpaqueIdentityMinimumProtocolVersion - 1;
	FMemory::Memcpy(
		V2Bootstrap.GetData() + V2Bootstrap.Num() - sizeof(uint64) - sizeof(uint32),
		&V2BootstrapVersion,
		sizeof(V2BootstrapVersion));
	TestTrue(TEXT("A v2 bootstrap that advertises the opaque-identity bit is incompatible (T05)"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			V2Bootstrap.GetData(), V2Bootstrap.Num(), Parsed) == EFrameResult::Incompatible);

	TArray<uint8> NextProtocol = ValidFrame;
	const uint32 NextProtocolVersion = TsRepWireCompat::TsRepProtocolVersion + 1;
	FMemory::Memcpy(
		NextProtocol.GetData() + NextProtocol.Num() - sizeof(uint64) - sizeof(uint32),
		&NextProtocolVersion,
		sizeof(NextProtocolVersion));
	TestTrue(TEXT("A one-revision newer bootstrap with current capabilities is incompatible"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			NextProtocol.GetData(), NextProtocol.Num(), Parsed) == EFrameResult::Incompatible);
	TestTrue(TEXT("An old caller-supplied window cannot admit a newer bootstrap"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			NextProtocol.GetData(), NextProtocol.Num(), Parsed, 100u) == EFrameResult::Incompatible);

	TArray<uint8> TooOldProtocol = ValidFrame;
	const uint32 TooOldProtocolVersion = TsRepWireCompat::GetMinimumCompatibleProtocolVersion(
		TsRepWireCompat::TsRepDefaultProtocolCompatibilityWindow) - 2;
	FMemory::Memcpy(
		TooOldProtocol.GetData() + TooOldProtocol.Num() - sizeof(uint64) - sizeof(uint32),
		&TooOldProtocolVersion,
		sizeof(TooOldProtocolVersion));
	TestTrue(TEXT("A bootstrap two revisions older is incompatible"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			TooOldProtocol.GetData(), TooOldProtocol.Num(), Parsed) == EFrameResult::Incompatible);

	TArray<uint8> MissingFeatures = ValidFrame;
	const uint64 MissingFeatureBits =
		TsRepWireCompat::TsRepRequiredFeatureBits & ~TsRepWireCompat::TsRepFeature_WireSession;
	FMemory::Memcpy(
		MissingFeatures.GetData() + MissingFeatures.Num() - sizeof(uint64),
		&MissingFeatureBits,
		sizeof(MissingFeatureBits));
	TestTrue(TEXT("A bootstrap missing a required feature is classified as incompatible"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			MissingFeatures.GetData(), MissingFeatures.Num(), Parsed) == EFrameResult::Incompatible);

	TArray<uint8> OptionalFeatures = ValidFrame;
	const uint64 OptionalFeatureBits = TsRepWireCompat::TsRepRequiredFeatureBitsV3 | (1ull << 63);
	FMemory::Memcpy(
		OptionalFeatures.GetData() + OptionalFeatures.Num() - sizeof(uint64),
		&OptionalFeatureBits,
		sizeof(OptionalFeatureBits));
	TestTrue(TEXT("A bootstrap may advertise optional features in addition to the required set"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			OptionalFeatures.GetData(), OptionalFeatures.Num(), Parsed) == EFrameResult::Valid);
	uint64 Unrelated = 123;
	TestTrue(TEXT("An unrelated datagram is not classified as bootstrap"),
		TsRepWireCompat::ParseEndpointBootstrapFrame(
			&Unrelated, sizeof(Unrelated), Parsed) == EFrameResult::NotBootstrap);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ClientHandshake_EndpointChallengeFrame,
	"RepMultiThreads.WireCompat.ClientHandshake.EndpointChallengeFrame",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ClientHandshake_EndpointChallengeFrame::RunTest(const FString&)
{
	using EFrameResult = TsRepWireCompat::EEndpointChallengeFrameResult;
	constexpr uint16 DSPort = 1001;
	constexpr uint16 ObservedPort = 49152;
	constexpr uint8 Watermark = 37;
	constexpr uint64 RequestNonce = 0x0123456789ABCDEFull;
	const FGuid Challenge(1, 2, 3, 4);

	FTsRepWriter Writer;
	uint64 Magic = TsRepWireCompat::EndpointChallengeMagic;
	uint8 Version = TsRepWireCompat::EndpointChallengeVersion;
	uint16 MutableDSPort = DSPort;
	uint16 MutableObservedPort = ObservedPort;
	uint8 MutableWatermark = Watermark;
	uint64 MutableRequestNonce = RequestNonce;
	FGuid MutableChallenge = Challenge;
	Writer << Magic;
	Writer << Version;
	Writer << MutableDSPort;
	Writer << MutableObservedPort;
	Writer << MutableWatermark;
	Writer << MutableRequestNonce;
	Writer << MutableChallenge;
	const TArray<uint8> ValidFrame = CopyWriterBuffer(Writer);
	TestEqual(TEXT("The encoded frame has the fixed protocol size"),
		ValidFrame.Num(), static_cast<int32>(TsRepWireCompat::EndpointChallengeFrameBytes));

	TsRepWireCompat::FEndpointChallengeFrame Parsed;
	TestTrue(TEXT("A complete challenge frame is accepted"),
		TsRepWireCompat::ParseEndpointChallengeFrame(
			ValidFrame.GetData(), ValidFrame.Num(), DSPort, Parsed) == EFrameResult::Valid);
	TestEqual(TEXT("The frame returns its target DS port"), Parsed.DSPort, DSPort);
	TestEqual(TEXT("The frame returns the observed source port"), Parsed.ObservedPort, ObservedPort);
	TestEqual(TEXT("The frame returns the watermark"), Parsed.Watermark, Watermark);
	TestEqual(TEXT("The frame returns the request nonce"), Parsed.RequestNonce, RequestNonce);
	TestTrue(TEXT("The frame returns the full 128-bit challenge"), Parsed.Challenge == Challenge);
	TAtomic<uint64> PendingRequestNonce(RequestNonce);
	TestFalse(TEXT("A wrong frame nonce neither authenticates nor clears the pending request"),
		TsRepWireCompat::TryConsumeEndpointRequestNonce(
			PendingRequestNonce, RequestNonce + 1));
	TestEqual(TEXT("The expected nonce remains pending after a wrong frame"),
		PendingRequestNonce.Load(), RequestNonce);
	TestTrue(TEXT("The matching frame nonce is atomically consumed"),
		TsRepWireCompat::TryConsumeEndpointRequestNonce(
			PendingRequestNonce, RequestNonce));
	TestEqual(TEXT("A consumed request nonce is cleared"),
		PendingRequestNonce.Load(), static_cast<uint64>(0));
	TestFalse(TEXT("A duplicate challenge frame cannot consume the nonce twice"),
		TsRepWireCompat::TryConsumeEndpointRequestNonce(
			PendingRequestNonce, RequestNonce));
	TestTrue(TEXT("The legacy three-byte Hello is classified for fail-closed handling"),
		TsRepWireCompat::IsLegacyEndpointHelloFrame(
			TsRepWireCompat::LegacyEndpointHelloFrameBytes));
	TestFalse(TEXT("An unrelated short frame is not classified as the legacy Hello"),
		TsRepWireCompat::IsLegacyEndpointHelloFrame(
			TsRepWireCompat::LegacyEndpointHelloFrameBytes - 1));

	TArray<uint8> Truncated = ValidFrame;
	Truncated.SetNum(Truncated.Num() - 1, EAllowShrinking::No);
	TestTrue(TEXT("A magic-prefixed truncated frame fails closed"),
		TsRepWireCompat::ParseEndpointChallengeFrame(
			Truncated.GetData(), Truncated.Num(), DSPort, Parsed) == EFrameResult::Malformed);
	TestEqual(TEXT("Malformed parsing clears the target DS port"), Parsed.DSPort, static_cast<uint16>(0));
	TestEqual(TEXT("Malformed parsing clears the observed port"), Parsed.ObservedPort, static_cast<uint16>(0));
	TestFalse(TEXT("Malformed parsing clears the challenge"), Parsed.Challenge.IsValid());
	TArray<uint8> Extended = ValidFrame;
	Extended.Add(0);
	TestTrue(TEXT("A magic-prefixed extended frame fails closed"),
		TsRepWireCompat::ParseEndpointChallengeFrame(
			Extended.GetData(), Extended.Num(), DSPort, Parsed) == EFrameResult::Malformed);

	TArray<uint8> WrongVersion = ValidFrame;
	WrongVersion[sizeof(uint64)] = TsRepWireCompat::EndpointChallengeVersion + 1;
	TestTrue(TEXT("An unsupported challenge-frame version is rejected"),
		TsRepWireCompat::ParseEndpointChallengeFrame(
			WrongVersion.GetData(), WrongVersion.Num(), DSPort, Parsed) == EFrameResult::Malformed);
	TestTrue(TEXT("A frame for another DS port is rejected"),
		TsRepWireCompat::ParseEndpointChallengeFrame(
			ValidFrame.GetData(), ValidFrame.Num(), DSPort + 1, Parsed) == EFrameResult::Malformed);

	TArray<uint8> ZeroObservedPort = ValidFrame;
	const int32 ObservedPortOffset = sizeof(uint64) + sizeof(uint8) + sizeof(uint16);
	ZeroObservedPort[ObservedPortOffset] = 0;
	ZeroObservedPort[ObservedPortOffset + 1] = 0;
	TestTrue(TEXT("A zero observed endpoint port is rejected"),
		TsRepWireCompat::ParseEndpointChallengeFrame(
			ZeroObservedPort.GetData(), ZeroObservedPort.Num(), DSPort, Parsed) == EFrameResult::Malformed);
	TArray<uint8> ZeroRequestNonce = ValidFrame;
	const int32 RequestNonceOffset = sizeof(uint64) + sizeof(uint8) +
		2 * sizeof(uint16) + sizeof(uint8);
	FMemory::Memzero(
		ZeroRequestNonce.GetData() + RequestNonceOffset, sizeof(uint64));
	TestTrue(TEXT("A zero request nonce is rejected"),
		TsRepWireCompat::ParseEndpointChallengeFrame(
			ZeroRequestNonce.GetData(), ZeroRequestNonce.Num(), DSPort, Parsed) ==
			EFrameResult::Malformed);
	TArray<uint8> ZeroChallenge = ValidFrame;
	FMemory::Memzero(
		ZeroChallenge.GetData() + ZeroChallenge.Num() - sizeof(FGuid), sizeof(FGuid));
	TestTrue(TEXT("An invalid zero challenge is rejected"),
		TsRepWireCompat::ParseEndpointChallengeFrame(
			ZeroChallenge.GetData(), ZeroChallenge.Num(), DSPort, Parsed) == EFrameResult::Malformed);

	TArray<uint8> GameplayBytes = ValidFrame;
	GameplayBytes[0] ^= 0xFF;
	TestTrue(TEXT("An unrelated gameplay frame is not claimed as a challenge"),
		TsRepWireCompat::ParseEndpointChallengeFrame(
			GameplayBytes.GetData(), GameplayBytes.Num(), DSPort, Parsed) == EFrameResult::NotChallenge);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_PortHandshakeAdmission,
	"RepMultiThreads.WireCompat.RouterDispatch.PortHandshakeAdmission",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_PortHandshakeAdmission::RunTest(const FString&)
{
	using namespace TsRepHandshakeAdmission;
	FState State;
	// The requested endpoint is the full DS-observed source; the per-source limit key is its
	// address without the port, matching what the production Msg_Port path passes.
	const FTsRepEndpointKey EndpointA = MakeEndpointKey(4, { 1, 2, 3, 4 }, 0x1001);
	const FTsRepEndpointKey EndpointA2 = MakeEndpointKey(4, { 1, 2, 3, 4 }, 0x1002);
	const FTsRepEndpointKey EndpointA3 = MakeEndpointKey(4, { 1, 2, 3, 4 }, 0x1003);
	const FTsRepEndpointKey EndpointB = MakeEndpointKey(4, { 5, 6, 7, 8 }, 0x2001);
	const FTsRepEndpointKey EndpointB2 = MakeEndpointKey(4, { 5, 6, 7, 8 }, 0x2002);
	const FTsRepEndpointKey SourceA = EndpointA.GetAddressOnly();
	const FTsRepEndpointKey SourceB = EndpointB.GetAddressOnly();
	uint64 GenerationA = 0;
	TestTrue(TEXT("The first port-validation attempt is admitted"),
		State.TryAdmit(1001, SourceA, EndpointA, 5001, 9001, 10.0, 5.0, 3, 2, GenerationA) ==
			EResult::Admitted);
	TestTrue(TEXT("An admitted attempt receives a nonzero generation"), GenerationA != 0);
	const FHandle HandleA { 1001, EndpointA, 9001, GenerationA, 5001 };
	uint64 RejectedGeneration = 99;
	TestTrue(TEXT("A duplicate burst is coalesced before AsyncTask"),
		State.TryAdmit(1001, SourceA, EndpointA, 5001, 9001, 10.1, 5.0, 3, 2, RejectedGeneration) ==
			EResult::Duplicate);
	TestEqual(TEXT("A rejected attempt clears its generation"), RejectedGeneration, static_cast<uint64>(0));

	uint64 GenerationA2 = 0;
	TestTrue(TEXT("A second claimed port from the source fits the per-source cap"),
		State.TryAdmit(1002, SourceA, EndpointA2, 5002, 9002, 10.2, 5.0, 3, 2, GenerationA2) ==
			EResult::Admitted);
	TestTrue(TEXT("A varied-port burst stops at the per-source cap"),
		State.TryAdmit(1003, SourceA, EndpointA3, 5003, 9003, 10.3, 5.0, 3, 2, RejectedGeneration) ==
			EResult::PerSourceLimit);
	uint64 GenerationB = 0;
	TestTrue(TEXT("Another source retains a slot"),
		State.TryAdmit(2001, SourceB, EndpointB, 6001, 9101, 10.4, 5.0, 3, 2, GenerationB) ==
			EResult::Admitted);
	TestTrue(TEXT("The global cap bounds a multi-source/varied-port burst"),
		State.TryAdmit(2002, SourceB, EndpointB2, 6002, 9102, 10.5, 5.0, 3, 2, RejectedGeneration) ==
			EResult::GlobalLimit);
	TestEqual(TEXT("Outstanding state is bounded at the global cap"), State.Num(), 3);
	TestEqual(TEXT("Per-source accounting is exact"), State.NumForSource(SourceA), 2);

	FHandle WrongGenerationHandleA = HandleA;
	++WrongGenerationHandleA.Generation;
	TestFalse(TEXT("A stale completion cannot release a newer generation"),
		State.Release(WrongGenerationHandleA, 11.0, 1.0));
	TestTrue(TEXT("The matching completion releases its admission lease"),
		State.Release(HandleA, 11.0, 1.0));
	TestEqual(TEXT("A completed attempt remains in its bounded cooldown slot"), State.NumForSource(SourceA), 2);
	TestEqual(TEXT("Completion decrements active work immediately"), State.NumActive(), 2);
	TestTrue(TEXT("The same client is deduplicated during cooldown"),
		State.TryAdmit(1001, SourceA, EndpointA, 5001, 9001, 11.5, 5.0, 3, 2, RejectedGeneration) ==
			EResult::Duplicate);

	int32 ExpiredCount = 0;
	uint64 RetryGeneration = 0;
	TestTrue(TEXT("An expired attempt can retry"),
		State.TryAdmit(1002, SourceA, EndpointA2, 5002, 9002, 15.5, 5.0, 3, 2, RetryGeneration,
			&ExpiredCount) == EResult::Admitted);
	TestEqual(TEXT("Expiry reaps the cooldown and other stale attempts"), ExpiredCount, 3);
	TestTrue(TEXT("An expiry retry gets a newer generation"), RetryGeneration > GenerationA2);
	TestEqual(TEXT("Only the retry remains after lazy expiry"), State.Num(), 1);

	FState SharedAgentCohort;
	TArray<FHandle> SharedAgentHandles;
	for (int32 ClientIndex = 0;
		ClientIndex < DefaultMaxOutstandingPerSource;
		++ClientIndex)
	{
		uint64 Generation = 0;
		TestTrue(TEXT("The default per-source window admits a high-count shared-agent cohort"),
			SharedAgentCohort.TryAdmit(
				3000 + ClientIndex,
				SourceA,
				MakeEndpointKey(4, { 192, 0, 2, static_cast<uint8>(1 + ClientIndex) },
					static_cast<uint16>(0x3000 + ClientIndex)),
				13000 + ClientIndex,
				23000 + ClientIndex,
				20.0,
				5.0,
				DefaultMaxOutstanding,
				DefaultMaxOutstandingPerSource,
				Generation) == EResult::Admitted);
		SharedAgentHandles.Add(FHandle {
			static_cast<uint64>(3000 + ClientIndex),
			MakeEndpointKey(4, { 192, 0, 2, static_cast<uint8>(1 + ClientIndex) },
				static_cast<uint16>(0x3000 + ClientIndex)),
			static_cast<uint64>(23000 + ClientIndex),
			Generation,
			static_cast<uint64>(13000 + ClientIndex)});
	}
	TestEqual(TEXT("The shared-agent cohort reaches the documented default window"),
		SharedAgentCohort.NumForSource(SourceA), DefaultMaxOutstandingPerSource);
	TestTrue(TEXT("A shared source cannot consume beyond its default reserved window"),
		SharedAgentCohort.TryAdmit(
			3999,
			SourceA,
			MakeEndpointKey(4, { 192, 0, 2, 250 }, 0x3999),
			13999,
			23999,
			20.0,
			5.0,
			DefaultMaxOutstanding,
			DefaultMaxOutstandingPerSource,
			RejectedGeneration) == EResult::PerSourceLimit);
	for (int32 ClientIndex = 0; ClientIndex < SharedAgentHandles.Num(); ++ClientIndex)
	{
		TestTrue(TEXT("Successful cohort attempts enter a bounded retry cooldown"),
			SharedAgentCohort.Release(
				SharedAgentHandles[ClientIndex], 20.1, 1.0));
	}
	TestTrue(TEXT("A new cohort is still held during the one-second cooldown"),
		SharedAgentCohort.TryAdmit(
			4000,
			SourceA,
			MakeEndpointKey(4, { 192, 0, 2, 251 }, 0x4000),
			14000,
			24000,
			20.5,
			5.0,
			DefaultMaxOutstanding,
			DefaultMaxOutstandingPerSource,
			RejectedGeneration) == EResult::PerSourceLimit);
	uint64 NextWindowGeneration = 0;
	TestTrue(TEXT("The full source window reopens when cooldown expires"),
		SharedAgentCohort.TryAdmit(
			4000,
			SourceA,
			MakeEndpointKey(4, { 192, 0, 2, 251 }, 0x4000),
			14000,
			24000,
			21.1,
			5.0,
			DefaultMaxOutstanding,
			DefaultMaxOutstandingPerSource,
			NextWindowGeneration) == EResult::Admitted);
	TestEqual(TEXT("Lazy expiry removes every completed slot from the prior window"),
		SharedAgentCohort.Num(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_PortHandshakePrimarySessionReplacement,
	"RepMultiThreads.WireCompat.RouterDispatch.PortHandshakePrimarySessionReplacement",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_PortHandshakePrimarySessionReplacement::RunTest(
	const FString&)
{
	using namespace TsRepHandshakeAdmission;
	FState State;
	constexpr uint64 ClientKey = 8001;
	constexpr uint64 PrimarySessionA = 7001;
	constexpr uint64 PrimarySessionB = 7002;
	const FTsRepEndpointKey EndpointA = MakeEndpointKey(4, { 192, 0, 2, 1 }, 0xC001);
	const FTsRepEndpointKey EndpointB = MakeEndpointKey(4, { 198, 51, 100, 1 }, 0xC002);
	const FTsRepEndpointKey SourceA = EndpointA.GetAddressOnly();
	const FTsRepEndpointKey SourceB = EndpointB.GetAddressOnly();
	constexpr uint64 RequestNonceA = 8001;
	constexpr uint64 RequestNonceB = 8002;
	const FGuid ChallengeA(1, 2, 3, 4);

	uint64 InvalidGeneration = 99;
	TestTrue(TEXT("A zero primary-session token is rejected"),
		State.TryAdmit(ClientKey, SourceA, EndpointA, 0, RequestNonceA, 1.0, 30.0, 1, 1,
			InvalidGeneration) == EResult::InvalidPrimarySession);
	TestEqual(TEXT("A rejected zero-token attempt clears its generation"),
		InvalidGeneration, static_cast<uint64>(0));
	TestEqual(TEXT("A rejected zero-token attempt consumes no slot"), State.Num(), 0);

	uint64 GenerationA = 0;
	TestTrue(TEXT("Primary session A is admitted before a challenge is bound"),
		State.TryAdmit(ClientKey, SourceA, EndpointA, PrimarySessionA, RequestNonceA,
			1.1, 30.0, 1, 1,
			GenerationA) == EResult::Admitted);
	const FHandle HandleA {
		ClientKey, EndpointA, RequestNonceA, GenerationA, PrimarySessionA };
	TestTrue(TEXT("Primary session A owns its challenge"),
		State.BindChallenge(HandleA, ChallengeA));
	TestEqual(TEXT("Session A owns one source slot"), State.NumForSource(SourceA), 1);
	TestEqual(TEXT("Session A owns one active slot"), State.NumActive(), 1);

	// The primary registry can advance to B before B's Msg_Port reaches this state machine. An A
	// callback that resolves the latest primary must not send or mark A's challenge with B's token.
	FHandle HandleAResolvedAsB = HandleA;
	HandleAResolvedAsB.PrimarySessionToken = PrimarySessionB;
	int32 SideEffects = 0;
	TestFalse(TEXT("A challenge callback cannot send to successor primary session B"),
		TryExecuteCurrent(
			State, HandleAResolvedAsB, [&SideEffects]() { ++SideEffects; }));
	TestFalse(TEXT("A challenge delivered to B cannot be marked as A's delivery"),
		State.MarkChallengeSent(HandleAResolvedAsB, ChallengeA, 1.15, 5.0));
	TestEqual(TEXT("The misrouted A callback produced no side effect"), SideEffects, 0);

	uint64 GenerationB = 0;
	TestTrue(TEXT("Primary session B atomically replaces A at the global cap"),
		State.TryAdmit(ClientKey, SourceB, EndpointB, PrimarySessionB, RequestNonceB,
			1.2, 30.0, 1, 1,
			GenerationB) == EResult::Admitted);
	const FHandle HandleB {
		ClientKey, EndpointB, RequestNonceB, GenerationB, PrimarySessionB };
	TestTrue(TEXT("The replacement receives a newer generation"), GenerationB > GenerationA);
	TestEqual(TEXT("Replacement keeps the global slot count stable"), State.Num(), 1);
	TestEqual(TEXT("Replacement releases A's source accounting"),
		State.NumForSource(SourceA), 0);
	TestEqual(TEXT("Replacement transfers source accounting to B"),
		State.NumForSource(SourceB), 1);
	TestEqual(TEXT("Replacement keeps active accounting exact"), State.NumActive(), 1);

	TestFalse(TEXT("A delayed callback from primary session A is a no-op"),
		TryExecuteCurrent(
			State, HandleA, [&SideEffects]() { ++SideEffects; }));
	TestEqual(TEXT("The stale callback produced no side effect"), SideEffects, 0);
	TestFalse(TEXT("A delayed callback cannot mark A's challenge after B replaces it"),
		State.MarkChallengeSent(HandleA, ChallengeA, 1.25, 5.0));
	TestFalse(TEXT("A stale release cannot release primary session B"),
		State.Release(HandleA, 1.3, 0.0));
	TestTrue(TEXT("Primary session B remains current"),
		State.IsCurrent(HandleB));
	TestTrue(TEXT("A retry from primary session B is still deduplicated"),
		State.TryAdmit(ClientKey, SourceB, EndpointB, PrimarySessionB, RequestNonceB,
			1.4, 30.0, 1, 1,
			InvalidGeneration) == EResult::Duplicate);
	TestTrue(TEXT("Primary session B can enter cooldown"),
		State.Release(HandleB, 1.5, 30.0));
	TestEqual(TEXT("Cooldown has no active work"), State.NumActive(), 0);

	uint64 GenerationC = 0;
	TestTrue(TEXT("A third primary session replaces B's cooldown slot"),
		State.TryAdmit(ClientKey, SourceA, EndpointA, PrimarySessionB + 1,
			RequestNonceB + 1, 1.6, 30.0, 1, 1,
			GenerationC) == EResult::Admitted);
	TestTrue(TEXT("Cooldown replacement remains monotonic"), GenerationC > GenerationB);
	TestEqual(TEXT("Cooldown replacement removes B's source accounting"),
		State.NumForSource(SourceB), 0);
	TestEqual(TEXT("Cooldown replacement owns exactly one active slot"),
		State.NumActive(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_PortHandshakeExactRetryAndRebind,
	"RepMultiThreads.WireCompat.RouterDispatch.PortHandshakeExactRetryAndRebind",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_PortHandshakeExactRetryAndRebind::RunTest(
	const FString&)
{
	using namespace TsRepHandshakeAdmission;
	FState State;
	constexpr uint64 ClientKey = 8501;
	const FTsRepEndpointKey EndpointA = MakeEndpointKey(4, { 192, 0, 2, 1 }, 0xC001);
	const FTsRepEndpointKey EndpointB = MakeEndpointKey(4, { 198, 51, 100, 1 }, 0xC002);
	const FTsRepEndpointKey SourceA = EndpointA.GetAddressOnly();
	const FTsRepEndpointKey SourceB = EndpointB.GetAddressOnly();
	constexpr uint64 PrimarySessionToken = 7501;
	constexpr uint64 RequestNonceA = 8501;
	constexpr uint64 RequestNonceB = 8502;
	const FGuid ChallengeA(1, 3, 5, 7);

	FRetryState RetryState;
	RetryState.Handle = { 1, EndpointA, 1, 1, 1 };
	RetryState.Challenge = FGuid(2, 4, 6, 8);
	RetryState.ChallengeExpiresAtSeconds = 999.0;
	uint64 GenerationA = 0;
	TestTrue(TEXT("The original authenticated tuple is admitted"),
		State.TryAdmit(
			ClientKey,
			SourceA,
			EndpointA,
			PrimarySessionToken,
			RequestNonceA,
			1.0,
			30.0,
			1,
			1,
			GenerationA,
			nullptr,
			&RetryState) == EResult::Admitted);
	TestFalse(TEXT("A non-duplicate admission clears the retry snapshot"),
		RetryState.Handle.IsValid());
	TestFalse(TEXT("A non-duplicate admission exposes no challenge"),
		RetryState.Challenge.IsValid());
	const FHandle HandleA {
		ClientKey, EndpointA, RequestNonceA, GenerationA, PrimarySessionToken };
	TestTrue(TEXT("The original attempt binds its one-time challenge"),
		State.BindChallenge(HandleA, ChallengeA));
	TestTrue(TEXT("The original challenge is marked sent"),
		State.MarkChallengeSent(HandleA, ChallengeA, 1.1, 5.0));
	TestTrue(TEXT("The sent attempt enters cooldown while preserving its proof window"),
		State.Release(HandleA, 1.1, 1.0));
	TestEqual(TEXT("Cooldown has no active validation work"), State.NumActive(), 0);

	uint64 DuplicateGeneration = 99;
	int32 ExpiredCount = -1;
	TestTrue(TEXT("An exact endpoint, nonce, and primary-session retry is coalesced"),
		State.TryAdmit(
			ClientKey,
			SourceA,
			EndpointA,
			PrimarySessionToken,
			RequestNonceA,
			1.2,
			30.0,
			1,
			1,
			DuplicateGeneration,
			&ExpiredCount,
			&RetryState) == EResult::Duplicate);
	TestEqual(TEXT("An exact retry allocates no new generation"),
		DuplicateGeneration, static_cast<uint64>(0));
	TestEqual(TEXT("An exact retry lazily expires no live slot"), ExpiredCount, 0);
	TestEqual(TEXT("The retry snapshot preserves the original client"),
		RetryState.Handle.ClientKey, ClientKey);
	TestEqual(TEXT("The retry snapshot preserves the original endpoint"),
		RetryState.Handle.SourceEndpoint, EndpointA);
	TestEqual(TEXT("The retry snapshot preserves the original nonce"),
		RetryState.Handle.RequestNonce, RequestNonceA);
	TestEqual(TEXT("The retry snapshot preserves the original generation"),
		RetryState.Handle.Generation, GenerationA);
	TestEqual(TEXT("The retry snapshot preserves the original primary session"),
		RetryState.Handle.PrimarySessionToken, PrimarySessionToken);
	TestTrue(TEXT("The retry snapshot returns the exact already-sent challenge"),
		RetryState.Challenge == ChallengeA);
	TestTrue(TEXT("A cooldown retry remains resendable inside the original proof window"),
		RetryState.HasResendableChallenge(1.2));
	TestEqual(TEXT("An exact retry preserves the global slot"), State.Num(), 1);
	TestEqual(TEXT("An exact retry preserves source accounting"),
		State.NumForSource(SourceA), 1);

	int32 RetrySideEffects = 0;
	TestTrue(TEXT("The exact current snapshot may resend its challenge"),
		TryExecuteChallengeRetry(
			State, RetryState, 1.2, [&RetrySideEffects]() { ++RetrySideEffects; }));
	TestEqual(TEXT("The current retry executes exactly once"), RetrySideEffects, 1);
	FHandle ConsumedHandle;
	TestTrue(TEXT("The original proof can still be consumed after a resend"),
		State.ConsumeChallenge(
			ClientKey,
			EndpointA,
			PrimarySessionToken,
			RequestNonceA,
			ChallengeA,
			1.25,
			ConsumedHandle));
	TestFalse(TEXT("A delayed retry cannot resend a consumed challenge"),
		TryExecuteChallengeRetry(
			State, RetryState, 1.25, [&RetrySideEffects]() { ++RetrySideEffects; }));
	TestEqual(TEXT("Consumed proof suppresses the delayed resend"), RetrySideEffects, 1);

	FRetryState ConsumedRetryState;
	TestTrue(TEXT("The same tuple remains coalesced after proof consumption"),
		State.TryAdmit(
			ClientKey,
			SourceA,
			EndpointA,
			PrimarySessionToken,
			RequestNonceA,
			1.26,
			30.0,
			1,
			1,
			DuplicateGeneration,
			nullptr,
			&ConsumedRetryState) == EResult::Duplicate);
	TestTrue(TEXT("The consumed attempt still returns its immutable handle"),
		ConsumedRetryState.Handle.IsValid());
	TestFalse(TEXT("A consumed challenge is never exposed for resend"),
		ConsumedRetryState.Challenge.IsValid());

	uint64 GenerationB = 0;
	TestTrue(TEXT("A different nonce on the authenticated primary replaces the old tuple"),
		State.TryAdmit(
			ClientKey,
			SourceA,
			EndpointA,
			PrimarySessionToken,
			RequestNonceB,
			1.3,
			30.0,
			1,
			1,
			GenerationB,
			nullptr,
			&ConsumedRetryState) == EResult::Admitted);
	const FHandle HandleB {
		ClientKey, EndpointA, RequestNonceB, GenerationB, PrimarySessionToken };
	TestTrue(TEXT("The nonce replacement receives a newer generation"),
		GenerationB > GenerationA);
	TestFalse(TEXT("A replacement clears any duplicate retry output"),
		ConsumedRetryState.Handle.IsValid());
	TestFalse(TEXT("The old tuple is stale after nonce replacement"),
		State.IsCurrent(HandleA));
	TestTrue(TEXT("The nonce replacement is current"), State.IsCurrent(HandleB));
	TestEqual(TEXT("Nonce replacement preserves the one-slot global cap"), State.Num(), 1);
	TestEqual(TEXT("Nonce replacement preserves source accounting"),
		State.NumForSource(SourceA), 1);
	TestEqual(TEXT("Nonce replacement restores one active validation"), State.NumActive(), 1);
	TestFalse(TEXT("A stale retry snapshot cannot execute after nonce replacement"),
		TryExecuteChallengeRetry(
			State, RetryState, 1.3, [&RetrySideEffects]() { ++RetrySideEffects; }));

	uint64 GenerationC = 0;
	TestTrue(TEXT("A different endpoint on the authenticated primary replaces the old tuple"),
		State.TryAdmit(
			ClientKey,
			SourceB,
			EndpointB,
			PrimarySessionToken,
			RequestNonceB,
			1.4,
			30.0,
			1,
			1,
			GenerationC) == EResult::Admitted);
	const FHandle HandleC {
		ClientKey, EndpointB, RequestNonceB, GenerationC, PrimarySessionToken };
	TestTrue(TEXT("The endpoint replacement receives a newer generation"),
		GenerationC > GenerationB);
	TestFalse(TEXT("The prior endpoint tuple is stale"), State.IsCurrent(HandleB));
	TestTrue(TEXT("The endpoint replacement is current"), State.IsCurrent(HandleC));
	TestEqual(TEXT("Endpoint replacement releases the old source"),
		State.NumForSource(SourceA), 0);
	TestEqual(TEXT("Endpoint replacement transfers accounting to the new source"),
		State.NumForSource(SourceB), 1);
	TestEqual(TEXT("Endpoint replacement keeps one global slot"), State.Num(), 1);
	TestEqual(TEXT("Endpoint replacement keeps one active validation"), State.NumActive(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_PortHandshakeChallengeGeneration,
	"RepMultiThreads.WireCompat.RouterDispatch.PortHandshakeChallengeGeneration",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_PortHandshakeChallengeGeneration::RunTest(const FString&)
{
	using namespace TsRepHandshakeAdmission;
	FState State;
	constexpr uint64 ClientKey = 9001;
	const FTsRepEndpointKey SourceEndpoint = MakeEndpointKey(4, { 192, 0, 2, 1 }, 0xC001);
	const FTsRepEndpointKey OtherSourceEndpoint = MakeEndpointKey(4, { 192, 0, 2, 1 }, 0xC002);
	const FTsRepEndpointKey Source = SourceEndpoint.GetAddressOnly();
	constexpr uint64 PrimarySessionToken = 7001;
	constexpr uint64 RequestNonce = 8001;
	const FGuid OldChallenge(1, 2, 3, 4);
	const FGuid NewChallenge(5, 6, 7, 8);
	const FGuid WrongChallenge(9, 10, 11, 12);

	uint64 OldGeneration = 0;
	TestTrue(TEXT("The old attempt is admitted"),
		State.TryAdmit(ClientKey, Source, SourceEndpoint, PrimarySessionToken,
			RequestNonce, 1.0, 1.0, 4, 4,
			OldGeneration) ==
			EResult::Admitted);
	const FHandle OldHandle {
		ClientKey, SourceEndpoint, RequestNonce, OldGeneration, PrimarySessionToken };
	TestTrue(TEXT("The old generation receives a nonzero one-time challenge"),
		State.BindChallenge(OldHandle, OldChallenge));
	FHandle UnsentProofHandle { 99, MakeEndpointKey(4, { 203, 0, 113, 99 }, 99), 99, 99, 99 };
	TestFalse(TEXT("A bound but undelivered challenge does not open the proof path"),
		State.HasPendingChallenge(
			ClientKey, SourceEndpoint, PrimarySessionToken, 1.0));
	TestFalse(TEXT("A bound but undelivered challenge cannot be consumed"),
		State.ConsumeChallenge(
			ClientKey,
			SourceEndpoint,
			PrimarySessionToken,
			RequestNonce,
			OldChallenge,
			1.0,
			UnsentProofHandle));
	TestFalse(TEXT("Rejected undelivered proof clears its output handle"),
		UnsentProofHandle.IsValid());
	TestTrue(TEXT("Only the current generation may mark its challenge delivered"),
		State.MarkChallengeSent(OldHandle, OldChallenge, 1.0, 0.1));
	TestTrue(TEXT("A delivered challenge opens the bounded proof path"),
		State.HasPendingChallenge(
			ClientKey, SourceEndpoint, PrimarySessionToken, 1.05));
	TestTrue(TEXT("The delivered attempt enters cooldown"),
		State.Release(OldHandle, 1.01, 0.0));

	uint64 NewGeneration = 0;
	TestTrue(TEXT("A successor is admitted after lazy expiry"),
		State.TryAdmit(ClientKey, Source, SourceEndpoint, PrimarySessionToken,
			RequestNonce, 1.2, 5.0, 4, 4,
			NewGeneration) ==
			EResult::Admitted);
	const FHandle NewHandle {
		ClientKey, SourceEndpoint, RequestNonce, NewGeneration, PrimarySessionToken };
	TestTrue(TEXT("The successor generation is monotonic"), NewGeneration > OldGeneration);
	TestTrue(TEXT("The successor receives its own challenge"),
		State.BindChallenge(NewHandle, NewChallenge));

	FHandle WrongEndpointHandle = NewHandle;
	WrongEndpointHandle.SourceEndpoint = OtherSourceEndpoint;
	FHandle WrongNonceHandle = NewHandle;
	++WrongNonceHandle.RequestNonce;
	FHandle WrongGenerationHandle = NewHandle;
	++WrongGenerationHandle.Generation;
	FHandle WrongTokenHandle = NewHandle;
	++WrongTokenHandle.PrimarySessionToken;
	int32 SideEffects = 0;
	TestFalse(TEXT("A wrong-endpoint callback is a no-op"),
		TryExecuteCurrent(
			State, WrongEndpointHandle, [&SideEffects]() { ++SideEffects; }));
	TestFalse(TEXT("A wrong-nonce callback is a no-op"),
		TryExecuteCurrent(
			State, WrongNonceHandle, [&SideEffects]() { ++SideEffects; }));
	TestFalse(TEXT("A wrong-generation callback is a no-op"),
		TryExecuteCurrent(
			State, WrongGenerationHandle, [&SideEffects]() { ++SideEffects; }));
	TestFalse(TEXT("A wrong-primary-token callback is a no-op"),
		TryExecuteCurrent(
			State, WrongTokenHandle, [&SideEffects]() { ++SideEffects; }));
	TestEqual(TEXT("No mismatched tuple executed a callback"), SideEffects, 0);
	TestFalse(TEXT("A wrong-endpoint callback cannot mark the challenge"),
		State.MarkChallengeSent(WrongEndpointHandle, NewChallenge, 1.2, 5.0));
	TestFalse(TEXT("A wrong-nonce callback cannot mark the challenge"),
		State.MarkChallengeSent(WrongNonceHandle, NewChallenge, 1.2, 5.0));
	TestFalse(TEXT("A wrong-generation callback cannot mark the challenge"),
		State.MarkChallengeSent(WrongGenerationHandle, NewChallenge, 1.2, 5.0));
	TestFalse(TEXT("A different primary session cannot claim the successor challenge"),
		State.MarkChallengeSent(WrongTokenHandle, NewChallenge, 1.2, 5.0));
	TestTrue(TEXT("The successor challenge is marked delivered"),
		State.MarkChallengeSent(NewHandle, NewChallenge, 1.2, 5.0));

	TestFalse(TEXT("A stale async callback cannot execute its side effect"),
		TryExecuteCurrent(State, OldHandle, [&SideEffects]() { ++SideEffects; }));
	TestEqual(TEXT("The stale callback leaves state untouched"), SideEffects, 0);
	TestFalse(TEXT("A stale callback cannot mark the old challenge again"),
		State.MarkChallengeSent(OldHandle, OldChallenge, 1.3, 5.0));
	FHandle ProofHandle;
	TestFalse(TEXT("The old generation's challenge cannot authorize the successor"),
		State.ConsumeChallenge(
			ClientKey, SourceEndpoint, PrimarySessionToken, RequestNonce, OldChallenge, 1.3,
			ProofHandle));
	TestFalse(TEXT("A wrong challenge is rejected"),
		State.ConsumeChallenge(
			ClientKey, SourceEndpoint, PrimarySessionToken, RequestNonce, WrongChallenge, 1.3,
			ProofHandle));
	TestFalse(TEXT("A valid challenge cannot be redeemed from another endpoint"),
		State.ConsumeChallenge(
			ClientKey, OtherSourceEndpoint, PrimarySessionToken, RequestNonce, NewChallenge, 1.3,
			ProofHandle));
	TestFalse(TEXT("A valid challenge cannot be redeemed by another primary session"),
		State.ConsumeChallenge(
			ClientKey, SourceEndpoint, PrimarySessionToken + 1, RequestNonce, NewChallenge, 1.3,
			ProofHandle));
	TestFalse(TEXT("A valid challenge cannot be redeemed under another wire session"),
		State.ConsumeChallenge(
			ClientKey, SourceEndpoint, PrimarySessionToken, RequestNonce + 1, NewChallenge, 1.3,
			ProofHandle));
	TestTrue(TEXT("The current challenge is accepted exactly once"),
		State.ConsumeChallenge(
			ClientKey, SourceEndpoint, PrimarySessionToken, RequestNonce, NewChallenge, 1.3,
			ProofHandle));
	TestEqual(TEXT("Proof returns the client it authorizes"),
		ProofHandle.ClientKey, ClientKey);
	TestEqual(TEXT("Proof returns the endpoint it authorizes"),
		ProofHandle.SourceEndpoint, SourceEndpoint);
	TestEqual(TEXT("Proof returns the request nonce it authorizes"),
		ProofHandle.RequestNonce, RequestNonce);
	TestEqual(TEXT("Proof returns the generation it authorizes"),
		ProofHandle.Generation, NewGeneration);
	TestEqual(TEXT("Proof returns the primary session that received the challenge"),
		ProofHandle.PrimarySessionToken, PrimarySessionToken);
	TestFalse(TEXT("A consumed challenge cannot be replayed"),
		State.ConsumeChallenge(
			ClientKey, SourceEndpoint, PrimarySessionToken, RequestNonce, NewChallenge, 1.3,
			ProofHandle));
	TestTrue(TEXT("The current generation may execute its side effect"),
		TryExecuteCurrent(State, NewHandle, [&SideEffects]() { ++SideEffects; }));
	TestEqual(TEXT("Only the current callback executed"), SideEffects, 1);
	TestTrue(TEXT("The completed successor enters cooldown"),
		State.Release(NewHandle, 1.4, 1.0));
	TestFalse(TEXT("A completed generation cannot execute a delayed side effect"),
		TryExecuteCurrent(State, NewHandle, [&SideEffects]() { ++SideEffects; }));
	uint64 CooldownGeneration = 99;
	TestTrue(TEXT("Consuming proof retains the primary token for cooldown deduplication"),
		State.TryAdmit(
			ClientKey, Source, SourceEndpoint, PrimarySessionToken,
			RequestNonce, 1.5, 5.0, 4, 4,
			CooldownGeneration) == EResult::Duplicate);
	TestEqual(TEXT("The cooldown duplicate has no generation"),
		CooldownGeneration, static_cast<uint64>(0));

	FState ExpiringChallengeState;
	uint64 ExpiringGeneration = 0;
	TestTrue(TEXT("The expiry fixture is admitted"),
		ExpiringChallengeState.TryAdmit(
			ClientKey, Source, SourceEndpoint, PrimarySessionToken,
			RequestNonce, 20.0, 30.0, 4, 4,
			ExpiringGeneration) == EResult::Admitted);
	const FHandle ExpiringHandle {
		ClientKey, SourceEndpoint, RequestNonce, ExpiringGeneration, PrimarySessionToken };
	TestTrue(TEXT("The expiry fixture receives a challenge"),
		ExpiringChallengeState.BindChallenge(ExpiringHandle, OldChallenge));
	TestTrue(TEXT("The expiry fixture challenge is delivered with a finite lifetime"),
		ExpiringChallengeState.MarkChallengeSent(
			ExpiringHandle, OldChallenge, 20.0, 5.0));
        TestTrue(TEXT("The expiry fixture enters a shorter cooldown"),
                ExpiringChallengeState.Release(ExpiringHandle, 20.0, 1.0));
        FRetryState ExpiringRetryState;
        uint64 ExpiringDuplicateGeneration = 99;
        TestTrue(TEXT("A duplicate admission returns the delivered challenge for retry"),
                ExpiringChallengeState.TryAdmit(
                        ClientKey, Source, SourceEndpoint, PrimarySessionToken,
                        RequestNonce, 21.2, 30.0, 4, 4, ExpiringDuplicateGeneration,
                        nullptr, &ExpiringRetryState) == EResult::Duplicate);
        TestEqual(TEXT("A duplicate admission does not allocate a new generation"),
                ExpiringDuplicateGeneration, static_cast<uint64>(0));
        TestTrue(TEXT("The duplicate snapshot is still resendable before expiry"),
                ExpiringRetryState.HasResendableChallenge(21.2));
        TestTrue(TEXT("A successful resend refreshes the proof lease"),
                ExpiringChallengeState.RefreshChallengeLease(
                        ExpiringRetryState, 21.2, 5.0));
        TestTrue(TEXT("The challenge remains pending after the shorter cooldown"),
                ExpiringChallengeState.HasPendingChallenge(
                        ClientKey, SourceEndpoint, PrimarySessionToken, 21.3));
	uint64 SweeperGeneration = 0;
	int32 SweeperExpiredCount = -1;
	TestTrue(TEXT("An unrelated admission can sweep without truncating the proof window"),
		ExpiringChallengeState.TryAdmit(
			ClientKey + 1, Source, MakeEndpointKey(4, { 192, 0, 2, 1 }, 0xC003),
			PrimarySessionToken + 1,
			RequestNonce + 1, 21.1, 30.0, 4, 4, SweeperGeneration,
			&SweeperExpiredCount) == EResult::Admitted);
        TestEqual(TEXT("The short cooldown did not expire the delivered challenge"),
                SweeperExpiredCount, 0);
        TestTrue(TEXT("The challenge remains pending until its proof lifetime"),
                ExpiringChallengeState.HasPendingChallenge(
                        ClientKey, SourceEndpoint, PrimarySessionToken, 26.1));
        TestFalse(TEXT("The challenge expires at its proof lifetime"),
                ExpiringChallengeState.HasPendingChallenge(
                        ClientKey, SourceEndpoint, PrimarySessionToken, 26.2));
        TestEqual(TEXT("The state slot expires with the challenge lifetime"),
                ExpiringChallengeState.Expire(26.2), 1);
	FHandle ExpiredProofHandle { 99, MakeEndpointKey(4, { 203, 0, 113, 99 }, 99), 99, 99, 99 };
	TestFalse(TEXT("An expired challenge cannot be consumed"),
		ExpiringChallengeState.ConsumeChallenge(
			ClientKey,
			SourceEndpoint,
			PrimarySessionToken,
			RequestNonce,
			OldChallenge,
                        26.2,
			ExpiredProofHandle));
	TestFalse(TEXT("Rejected expired proof clears its output handle"),
		ExpiredProofHandle.IsValid());

	State.Reset();
	TestFalse(TEXT("Lifecycle reset invalidates delayed callbacks"),
		TryExecuteCurrent(State, NewHandle, [&SideEffects]() { ++SideEffects; }));
	uint64 PostResetGeneration = 0;
	TestTrue(TEXT("A new session may admit the client"),
		State.TryAdmit(ClientKey, Source, SourceEndpoint, PrimarySessionToken + 1,
			RequestNonce + 1, 10.0, 5.0, 4, 4,
			PostResetGeneration) ==
			EResult::Admitted);
	TestTrue(TEXT("Reset preserves generation monotonicity"),
		PostResetGeneration > NewGeneration && PostResetGeneration > OldGeneration);
	const FHandle PostResetHandle {
		ClientKey,
		SourceEndpoint,
		RequestNonce + 1,
		PostResetGeneration,
		PrimarySessionToken + 1 };
	TestFalse(TEXT("A stale release cannot release the new session"),
		State.Release(NewHandle, 10.1, 0.0));
	TestTrue(TEXT("The post-reset admission remains current"),
		State.IsCurrent(PostResetHandle));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ClientHandshake_RetrySocketAndNonceBinding,
	"RepMultiThreads.WireCompat.ClientHandshake.RetrySocketAndNonceBinding",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ClientHandshake_RetrySocketAndNonceBinding::RunTest(const FString&)
{
	using namespace TsRepClientHandshakePolicy;
	FEndpointHandshakeState State;
	FPortRequest Request;
	const FGuid SecretA(1, 2, 3, 4);
	const FGuid SecretB(5, 6, 7, 8);
	const FGuid Challenge(9, 10, 11, 12);
	constexpr uint64 Nonce = 0x123456789ABCDEFull;

	TestTrue(TEXT("A fresh primary credential is installed"),
		State.InstallBootstrapSecret(SecretA));
	const uint64 SocketGeneration = State.OnSocketCreated();
	TestTrue(TEXT("A fresh request is allocated on the current socket"),
		State.BeginOrReusePortRequest(Nonce, Request) == EBeginPortRequestResult::Fresh);
	TestEqual(TEXT("The fresh request carries the socket generation"),
		Request.SocketGeneration, SocketGeneration);
	TestTrue(TEXT("The fresh request carries the primary credential"),
		Request.BootstrapSecret == SecretA);

	FPortRequest Retry;
	TestTrue(TEXT("A retry reuses the outstanding request"),
		State.BeginOrReusePortRequest(Nonce + 1, Retry) == EBeginPortRequestResult::Retry);
	TestEqual(TEXT("A retry retains the exact nonce"), Retry.RequestNonce, Nonce);
	TestEqual(TEXT("A retry retains the exact socket generation"),
		Retry.SocketGeneration, SocketGeneration);

	uint64 QueuedGeneration = 0;
	TestFalse(TEXT("A challenge for another nonce is rejected"),
		State.TryQueueChallenge(Nonce + 1, Challenge, QueuedGeneration));
	TestTrue(TEXT("The exact challenge is queued"),
		State.TryQueueChallenge(Nonce, Challenge, QueuedGeneration));
	TestEqual(TEXT("The pending proof carries its socket generation"),
		QueuedGeneration, SocketGeneration);
	TestTrue(TEXT("A proof-pending request cannot be replaced"),
		State.BeginOrReusePortRequest(Nonce + 1, Retry) ==
			EBeginPortRequestResult::ProofPending);

	State.OnSocketDestroyed();
	const uint64 ReplacementGeneration = State.OnSocketCreated();
	TestTrue(TEXT("Socket replacement advances the generation"),
		ReplacementGeneration > SocketGeneration);
	TestFalse(TEXT("A queued proof cannot execute on the replacement socket"),
		State.CanSendProof(Nonce, SocketGeneration, Challenge));
	TestTrue(TEXT("A rotated primary credential invalidates pending state"),
		State.InstallBootstrapSecret(SecretB));
	TestFalse(TEXT("Periodic delivery of the same credential is idempotent"),
		State.InstallBootstrapSecret(SecretB));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ClientHandshake_BufferedChallengeReplacement,
	"RepMultiThreads.WireCompat.ClientHandshake.BufferedChallengeReplacement",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ClientHandshake_BufferedChallengeReplacement::RunTest(const FString&)
{
	using namespace TsRepClientHandshakePolicy;
	FEndpointHandshakeState State;
	TestTrue(TEXT("primary credential installed"), State.InstallBootstrapSecret(FGuid(1, 2, 3, 4)));
	const uint64 SocketGeneration = State.OnSocketCreated();
	constexpr uint64 Nonce = 91;
	FPortRequest Request;
	TestTrue(TEXT("port request starts on this socket"),
		State.BeginOrReusePortRequest(Nonce, Request) == EBeginPortRequestResult::Fresh);
	const FGuid OldChallenge(5, 6, 7, 8);
	const FGuid MiddleChallenge(9, 10, 11, 12);
	const FGuid LatestChallenge(13, 14, 15, 16);
	uint64 QueuedSocket = 0;
	TestTrue(TEXT("first buffered challenge queued"),
		State.TryQueueChallenge(Nonce, OldChallenge, QueuedSocket));
	TestFalse(TEXT("a different nonce cannot replace the queue"),
		State.TryQueueChallenge(Nonce + 1, MiddleChallenge, QueuedSocket));
	TestTrue(TEXT("second buffered challenge replaces first"),
		State.TryQueueChallenge(Nonce, MiddleChallenge, QueuedSocket));
	TestTrue(TEXT("third buffered challenge replaces second"),
		State.TryQueueChallenge(Nonce, LatestChallenge, QueuedSocket));
	TestEqual(TEXT("replacement retains socket generation"), QueuedSocket, SocketGeneration);
	TestFalse(TEXT("first queued work cannot send a stale proof"),
		State.CanSendProof(Nonce, SocketGeneration, OldChallenge));
	TestFalse(TEXT("second queued work cannot send a stale proof"),
		State.CanSendProof(Nonce, SocketGeneration, MiddleChallenge));
	TestTrue(TEXT("only latest queued work may send"),
		State.CanSendProof(Nonce, SocketGeneration, LatestChallenge));
	TestTrue(TEXT("latest proof is tentatively sent"),
		State.CompleteProof(Nonce, SocketGeneration, LatestChallenge, true, 100.0));
	TestFalse(TEXT("duplicate primary challenge does not reset proof budget"),
		State.TryQueueChallenge(Nonce, LatestChallenge, QueuedSocket));
	TestTrue(TEXT("newer challenge may replace an unconfirmed proof"),
		State.TryQueueChallenge(Nonce, MiddleChallenge, QueuedSocket));
	TestTrue(TEXT("newer challenge is classified as a fresh proof publication"),
		State.IsProofRefresh(Nonce, SocketGeneration, MiddleChallenge));
	FProofRetry Retry;
	TestTrue(TEXT("old proof is not retried while replacement is queued"),
		State.BeginProofRetry(Nonce, 101.0, Retry) == EProofRetryResult::None);
	TestFalse(TEXT("old socket cannot execute replacement"),
		State.CanSendProof(Nonce, SocketGeneration + 1, MiddleChallenge));
	TestTrue(TEXT("refresh records the new exact challenge"),
		State.CompleteProof(Nonce, SocketGeneration, MiddleChallenge, true, 101.0));
	TestTrue(TEXT("refresh starts a new bounded retry window"),
		State.BeginProofRetry(Nonce, 102.0, Retry) == EProofRetryResult::Retry);
	TestTrue(TEXT("new retry uses the refreshed challenge"), Retry.Challenge == MiddleChallenge);
	TestEqual(TEXT("new retry starts at attempt one"), Retry.Attempt, uint32(1));
	TestTrue(TEXT("another challenge can queue while proof awaits confirmation"),
		State.TryQueueChallenge(Nonce, OldChallenge, QueuedSocket));
	TestTrue(TEXT("authenticated downstream confirms the existing proof"),
		State.ConfirmProof(Nonce, SocketGeneration));
	TestFalse(TEXT("confirmation invalidates queued replacement work"),
		State.CanSendProof(Nonce, SocketGeneration, OldChallenge));
	TestTrue(TEXT("confirmed proof releases the port request gate"),
		State.BeginOrReusePortRequest(Nonce + 1, Request) == EBeginPortRequestResult::Fresh);
	return true;
}

// The endpoint-proof budget is a wall clock, but a local game-thread stall makes the peer's
// liveness unobservable without meaning the peer is gone. BlockTillLevelStreamingCompleted runs
// outside the PreLoadMap/PostLoadMapWithWorld window that bReconnectWatchdogPausedForMapLoad
// covers, so a 44 s room-transition stall used to burn all 8 retries and close a healthy
// connection. The rep worker now pauses the budget while the heartbeat is stale and restarts it
// afterwards. Pausing *without* resetting would only defer the close, because BeginProofRetry
// returns Exhausted as soon as Attempt >= MaxProofRetries — that is the property asserted here.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ClientHandshake_ProofBudgetPausedDuringGameThreadStall,
	"RepMultiThreads.WireCompat.ClientHandshake.ProofBudgetPausedDuringGameThreadStall",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ClientHandshake_ProofBudgetPausedDuringGameThreadStall::RunTest(const FString&)
{
	using namespace TsRepClientHandshakePolicy;

	// The pause predicate: only a stamped-but-stale heartbeat pauses the budget.
	TestFalse(TEXT("never-stamped heartbeat does not pause"),
		ShouldPauseProofRetryForStall(0.0, 1000.0, 5.0));
	TestFalse(TEXT("fresh heartbeat does not pause"),
		ShouldPauseProofRetryForStall(999.0, 1000.0, 5.0));
	TestFalse(TEXT("heartbeat exactly at the threshold does not pause"),
		ShouldPauseProofRetryForStall(995.0, 1000.0, 5.0));
	TestTrue(TEXT("stale heartbeat pauses"),
		ShouldPauseProofRetryForStall(994.9, 1000.0, 5.0));
	TestTrue(TEXT("a long stall pauses"), ShouldPauseProofRetryForStall(956.0, 1000.0, 5.0));
	TestFalse(TEXT("zero threshold disables the pause"),
		ShouldPauseProofRetryForStall(1.0, 1000.0, 0.0));
	TestFalse(TEXT("negative threshold disables the pause"),
		ShouldPauseProofRetryForStall(1.0, 1000.0, -1.0));

	// The budget restart. Exhaustion is only recoverable because ResetProofAttempts zeroes the
	// attempt counter; a pure pause would leave the next tick one step from Exhausted.
	FEndpointHandshakeState State;
	const FGuid Secret(1, 2, 3, 4);
	const FGuid Challenge(5, 6, 7, 8);
	constexpr uint64 Wire = 77;
	TestTrue(TEXT("primary credential installed"), State.InstallBootstrapSecret(Secret));
	const uint64 SocketGeneration = State.OnSocketCreated();
	FPortRequest Request;
	TestTrue(TEXT("request begins on exact socket"),
		State.BeginOrReusePortRequest(Wire, Request) == EBeginPortRequestResult::Fresh);
	uint64 ChallengeSocket = 0;
	TestTrue(TEXT("matching primary challenge queued"),
		State.TryQueueChallenge(Wire, Challenge, ChallengeSocket));
	TestTrue(TEXT("tentative proof send retains retransmission identity"),
		State.CompleteProof(Wire, SocketGeneration, Challenge, true, 100.0));
	TestEqual(TEXT("budget starts at zero attempts"), State.GetProofAttempt(), uint32(0));
	FProofRetry Retry;
	for (uint32 Attempt = 1; Attempt <= MaxProofRetries; ++Attempt)
	{
		TestTrue(TEXT("bounded retry available before ceiling"),
			State.BeginProofRetry(Wire, 100.0 + Attempt, Retry) == EProofRetryResult::Retry);
		TestEqual(TEXT("attempt counter progresses"), State.GetProofAttempt(), Attempt);
	}
	TestTrue(TEXT("unconfirmed proof reaches terminal decision"),
		State.BeginProofRetry(Wire, 101.0 + MaxProofRetries, Retry) == EProofRetryResult::Exhausted);
	TestEqual(TEXT("exhausted budget sits at the ceiling"),
		State.GetProofAttempt(), MaxProofRetries);
	TestTrue(TEXT("exhausted proof is still awaiting confirmation"), State.HasUnconfirmedProof());

	State.ResetProofAttempts();
	TestEqual(TEXT("restart clears the attempt counter"), State.GetProofAttempt(), uint32(0));
	TestTrue(TEXT("restart keeps the proof awaiting confirmation"), State.HasUnconfirmedProof());
	TestTrue(TEXT("restart does not wait out the retry interval"),
		State.BeginProofRetry(Wire, 102.0, Retry) == EProofRetryResult::Retry);
	TestEqual(TEXT("restart resumes at attempt one"), Retry.Attempt, uint32(1));
	TestTrue(TEXT("restart keeps the exact challenge"), Retry.Challenge == Challenge);
	TestEqual(TEXT("restart keeps the nonce"), Retry.RequestNonce, Wire);
	TestEqual(TEXT("restart keeps the socket generation"), Retry.SocketGeneration, SocketGeneration);

	// A restart must not resurrect a proof that has since been confirmed.
	TestTrue(TEXT("confirmed proof releases the gate"), State.ConfirmProof(Wire, SocketGeneration));
	State.ResetProofAttempts();
	TestFalse(TEXT("restart on a confirmed proof does not resurrect it"),
		State.HasUnconfirmedProof());
	TestTrue(TEXT("confirmed proof is not retried after a restart"),
		State.BeginProofRetry(Wire, 200.0, Retry) == EProofRetryResult::None);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_ClientHandshake_LostProofRetry,
	"RepMultiThreads.WireCompat.ClientHandshake.LostProofRetry",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_ClientHandshake_LostProofRetry::RunTest(const FString&)
{
	using namespace TsRepClientHandshakePolicy;
	FEndpointHandshakeState State;
	const FGuid Secret(1, 2, 3, 4);
	const FGuid Challenge(5, 6, 7, 8);
	constexpr uint64 Wire = 91;
	TestTrue(TEXT("primary credential installed"), State.InstallBootstrapSecret(Secret));
	const uint64 SocketGeneration = State.OnSocketCreated();
	FPortRequest Request;
	TestTrue(TEXT("request begins on exact socket"),
		State.BeginOrReusePortRequest(Wire, Request) == EBeginPortRequestResult::Fresh);
	uint64 ChallengeSocket = 0;
	TestTrue(TEXT("matching primary challenge queued"),
		State.TryQueueChallenge(Wire, Challenge, ChallengeSocket));
	TestEqual(TEXT("challenge retains socket generation"), ChallengeSocket, SocketGeneration);
	TestTrue(TEXT("tentative proof send retains retransmission identity"),
		State.CompleteProof(Wire, SocketGeneration, Challenge, true, 100.0));
	TestTrue(TEXT("proof is unconfirmed after local UDP send"), State.HasUnconfirmedProof());
	TestTrue(TEXT("new port request cannot replace unconfirmed wire"),
		State.BeginOrReusePortRequest(Wire + 1, Request) == EBeginPortRequestResult::ProofPending);
	FProofRetry Retry;
	TestTrue(TEXT("retry waits for interval"),
		State.BeginProofRetry(Wire, 100.5, Retry) == EProofRetryResult::None);
	TestTrue(TEXT("another wire cannot spend retry budget"),
		State.BeginProofRetry(Wire + 1, 101.0, Retry) == EProofRetryResult::None);
	TestTrue(TEXT("lost proof is retried"),
		State.BeginProofRetry(Wire, 101.0, Retry) == EProofRetryResult::Retry);
	TestEqual(TEXT("retry keeps nonce"), Retry.RequestNonce, Wire);
	TestEqual(TEXT("retry keeps socket generation"), Retry.SocketGeneration, SocketGeneration);
	TestTrue(TEXT("retry keeps exact challenge"), Retry.Challenge == Challenge);
	TestEqual(TEXT("first retry is counted"), Retry.Attempt, uint32(1));
	TestFalse(TEXT("stale wire cannot confirm"), State.ConfirmProof(Wire + 1, SocketGeneration));
	TestFalse(TEXT("stale socket cannot confirm"), State.ConfirmProof(Wire, SocketGeneration + 1));
	TestTrue(TEXT("validated downstream wire confirms proof"),
		State.ConfirmProof(Wire, SocketGeneration));
	TestFalse(TEXT("confirmed proof is not retried"), State.HasUnconfirmedProof());
	TestTrue(TEXT("confirmed proof does not exhaust later"),
		State.BeginProofRetry(Wire, 200.0, Retry) == EProofRetryResult::None);

	TestTrue(TEXT("new request allowed after confirmation"),
		State.BeginOrReusePortRequest(Wire + 1, Request) == EBeginPortRequestResult::Fresh);
	TestTrue(TEXT("new challenge queued"),
		State.TryQueueChallenge(Wire + 1, Challenge, ChallengeSocket));
	TestTrue(TEXT("new proof sent"),
		State.CompleteProof(Wire + 1, SocketGeneration, Challenge, true, 300.0));
	for (uint32 Attempt = 1; Attempt <= MaxProofRetries; ++Attempt)
	{
		TestTrue(TEXT("bounded retry available before ceiling"),
			State.BeginProofRetry(Wire + 1, 300.0 + Attempt, Retry) == EProofRetryResult::Retry);
		TestEqual(TEXT("retry count progresses"), Retry.Attempt, Attempt);
	}
	TestTrue(TEXT("unconfirmed proof reaches terminal decision"),
		State.BeginProofRetry(Wire + 1, 301.0 + MaxProofRetries, Retry) ==
			EProofRetryResult::Exhausted);
	State.OnSocketDestroyed();
	TestFalse(TEXT("socket teardown cancels terminal retry"), State.HasUnconfirmedProof());
	const uint64 ReplacementSocket = State.OnSocketCreated();
	TestTrue(TEXT("replacement socket has a new generation"), ReplacementSocket > SocketGeneration);
	TestTrue(TEXT("stale proof cannot retry on replacement socket"),
		State.BeginProofRetry(Wire + 1, 400.0, Retry) == EProofRetryResult::None);
	TestFalse(TEXT("stale proof cannot confirm on replacement socket"),
		State.ConfirmProof(Wire + 1, SocketGeneration));
	FEndpointHandshakeState FailedSendState;
	FailedSendState.InstallBootstrapSecret(Secret);
	const uint64 FailedSendSocket = FailedSendState.OnSocketCreated();
	TestTrue(TEXT("failed-send fixture starts request"),
		FailedSendState.BeginOrReusePortRequest(1001, Request) == EBeginPortRequestResult::Fresh);
	TestTrue(TEXT("failed-send fixture queues challenge"),
		FailedSendState.TryQueueChallenge(1001, Challenge, ChallengeSocket));
	TestTrue(TEXT("failed local send reopens exact request"),
		FailedSendState.CompleteProof(1001, FailedSendSocket, Challenge, false, 500.0));
	TestFalse(TEXT("failed local send retains no tentative proof"),
		FailedSendState.HasUnconfirmedProof());
	TestTrue(TEXT("failed local send retains nonce for request retry"),
		FailedSendState.BeginOrReusePortRequest(1002, Request) == EBeginPortRequestResult::Retry);
	TestEqual(TEXT("failed send retained original request nonce"), Request.RequestNonce, uint64(1001));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_EndpointProof_DuplicateNoOp,
	"RepMultiThreads.WireCompat.EndpointProof.DuplicateNoOp",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_EndpointProof_DuplicateNoOp::RunTest(const FString&)
{
	using namespace TsRepWireCompat;
	TestTrue(TEXT("fresh consumed challenge publishes once"),
		ClassifyEndpointProof(true, false, false) ==
			EEndpointProofAction::PublishConsumedChallenge);
	TestTrue(TEXT("already accepted exact-wire proof reaches duplicate branch"),
		CanDispatchClientMessage(Msg_HandShake, true, true, false, true, true));
	TestTrue(TEXT("accepted exact-wire duplicate is a route and fanout no-op"),
		ClassifyEndpointProof(false, true, true) == EEndpointProofAction::DuplicateNoOp);
	TestTrue(TEXT("same endpoint with old wire cannot masquerade as duplicate"),
		ClassifyEndpointProof(false, true, false) == EEndpointProofAction::Reject);
	TestTrue(TEXT("matching wire at unauthenticated endpoint cannot masquerade as duplicate"),
		ClassifyEndpointProof(false, false, true) == EEndpointProofAction::Reject);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_PortHandshakeSamePortRetry,
	"RepMultiThreads.WireCompat.RouterDispatch.PortHandshakeSamePortRetry",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_PortHandshakeSamePortRetry::RunTest(const FString&)
{
	using EEndpointOwnership = FServerBroadcastClientsData::EEndpointOwnership;
	constexpr PLAYER_UNIQUE_TYPE ClientA = 0xC0000201FF01ull;
	constexpr PLAYER_UNIQUE_TYPE ClientB = 0xC6336402FF02ull;
	constexpr uint16 SharedPort = 49150;
	constexpr uint64 ClientAPrimarySession = 101;
	constexpr uint64 ClientAReplacementPrimarySession = 201;
	constexpr uint64 ClientBPrimarySession = 102;
	constexpr uint64 SameNatSiblingPrimarySession = 103;
	const FString ClientAIp = TEXT("192.0.2.1");
	const FString ClientBIp = TEXT("198.51.100.2");
	constexpr PLAYER_UNIQUE_TYPE SameNatSibling = 0x90123456789ABCDEull;
	constexpr uint16 SameNatSiblingPort = 49152;
	const FTsRepEndpointKey ClientAEndpoint = MakeEndpointKey(4, { 192, 0, 2, 1 }, SharedPort);
	const FTsRepEndpointKey ClientBEndpoint = MakeEndpointKey(4, { 198, 51, 100, 2 }, SharedPort);
	const FTsRepEndpointKey SameNatSiblingEndpoint =
		MakeEndpointKey(4, { 192, 0, 2, 1 }, SameNatSiblingPort);

	FServerBroadcastClientsData& Clients = FServerBroadcastClientsData::Get();
	auto DestroyCurrentRoute = [&Clients](const PLAYER_UNIQUE_TYPE PlayerUniqueId)
	{
		if (Clients.Contains(PlayerUniqueId))
		{
			return Clients.Destroy(
				PlayerUniqueId,
				Clients.GetEndpointGeneration(PlayerUniqueId),
				Clients.GetPrimarySessionToken(PlayerUniqueId));
		}
		return true;
	};
	DestroyCurrentRoute(ClientA);
	DestroyCurrentRoute(ClientB);
	DestroyCurrentRoute(SameNatSibling);
	TestTrue(TEXT("The first authenticated endpoint generation is installed"),
		Clients.Add(ClientA, 10001, ClientAIp, SharedPort, 10, ClientAPrimarySession));
	TestTrue(TEXT("Replaying the same generation and exact endpoint is idempotent"),
		Clients.Add(ClientA, 10001, ClientAIp, SharedPort, 10, ClientAPrimarySession));
	TestFalse(TEXT("The same generation cannot change its endpoint"),
		Clients.Add(ClientA, 10001, ClientAIp, SharedPort + 1, 10, ClientAPrimarySession));
	TestFalse(TEXT("The same generation cannot be reassigned to another primary session"),
		Clients.Add(ClientA, 10001, ClientAIp, SharedPort, 10, ClientBPrimarySession));

	TestTrue(TEXT("The exact registered endpoint is owned by the same client"),
		Clients.GetEndpointOwnership(ClientAEndpoint, ClientA) ==
			EEndpointOwnership::OwnedByClient);
	TestTrue(TEXT("The exact registered endpoint is a collision for a different client"),
		Clients.GetEndpointOwnership(ClientAEndpoint, ClientB) ==
			EEndpointOwnership::OwnedByOtherClient);
	TestTrue(TEXT("A different IPv4 address may independently use the same UDP port"),
		Clients.GetEndpointOwnership(ClientBEndpoint, ClientB) ==
			EEndpointOwnership::Available);
	TestTrue(TEXT("The hot-path exact lookup accepts only the owning client and endpoint"),
		Clients.OwnsEndpoint(ClientAEndpoint, ClientA));
	TestFalse(TEXT("A shared port on another address is not the installed endpoint"),
		Clients.OwnsEndpoint(ClientBEndpoint, ClientA));
	TestTrue(TEXT("A same-NAT sibling sees ClientA's endpoint as owned by another identity"),
		Clients.GetEndpointOwnership(ClientAEndpoint, SameNatSibling) ==
			EEndpointOwnership::OwnedByOtherClient);
	TestTrue(TEXT("A same-NAT sibling can install its own distinct secondary endpoint"),
		Clients.Add(SameNatSibling, 10003, ClientAIp, SameNatSiblingPort, 10,
			SameNatSiblingPrimarySession));
	TestFalse(TEXT("The same-NAT sibling endpoint cannot authenticate ClientA"),
		Clients.OwnsEndpoint(SameNatSiblingEndpoint, ClientA));

	TestTrue(TEXT("A second client can install the same port on another address"),
		Clients.Add(ClientB, 10002, ClientBIp, SharedPort, 11, ClientBPrimarySession));
	TestTrue(TEXT("The second exact endpoint is owned by the second client"),
		Clients.GetEndpointOwnership(ClientBEndpoint, ClientB) ==
			EEndpointOwnership::OwnedByClient);

	// Treat an endpoint generation as a complete session boundary. A replacement must not inherit
	// the old session's accepted handshake, reliability sequence, or resend payloads even when the
	// player id and NAT address are reused.
	constexpr uint8 CachedPayload = 0x5A;
	const int32 DividedCacheBaseline = Clients.GetCachedDividedPacketDataCount();
	TestTrue(TEXT("The original route can complete its handshake before replacement"),
		Clients.AcceptConnection(ClientA, 10, ClientAPrimarySession));
	const uint16 CachedRawPacketId = Clients.GeneratePacketId(ClientA);
	TestTrue(TEXT("The original route allocates a reliability packet id"), CachedRawPacketId > 0);
	Clients.AddCachedRawData(ClientA, EServerRawDataType::DataType_Global,
		CachedRawPacketId, &CachedPayload, sizeof(CachedPayload));
	Clients.AddCachedDividedPacketData(ClientA, 77, &CachedPayload,
		sizeof(CachedPayload), 0);
	TestEqual(TEXT("The original route owns one cached raw packet"),
		Clients.GetCachedRawDataCount(ClientA), 1);
	TestEqual(TEXT("The original route owns one cached divided packet"),
		Clients.GetCachedDividedPacketDataCount(), DividedCacheBaseline + 1);

	constexpr uint16 ReboundPort = 49151;
	const FTsRepEndpointKey ReboundEndpoint = MakeEndpointKey(4, { 192, 0, 2, 1 }, ReboundPort);
	TestTrue(TEXT("A newer endpoint generation may rebind the client"),
		Clients.Add(ClientA, 10001, ClientAIp, ReboundPort, 12,
			ClientAReplacementPrimarySession));
	TestFalse(TEXT("A delayed older generation cannot roll the endpoint back"),
		Clients.Add(ClientA, 10001, ClientAIp, SharedPort, 10, ClientAPrimarySession));
	TestTrue(TEXT("The newer endpoint remains installed after the stale add"),
		Clients.OwnsEndpoint(ReboundEndpoint, ClientA));
	TestFalse(TEXT("The superseded endpoint no longer authenticates the client"),
		Clients.OwnsEndpoint(ClientAEndpoint, ClientA));
	TestFalse(TEXT("A replacement route does not inherit handshake acceptance"),
		Clients.IsHandshakeAccepted(ClientA));
	TestEqual(TEXT("A replacement route resets the reliability packet id"),
		Clients.GetPacketId(ClientA), static_cast<uint16>(0));
	TestEqual(TEXT("A replacement route drops the old raw resend cache"),
		Clients.GetCachedRawDataCount(ClientA), 0);
	TestEqual(TEXT("A replacement route drops the old divided resend cache"),
		Clients.GetCachedDividedPacketDataCount(), DividedCacheBaseline);
	TestFalse(TEXT("A delayed handshake acceptance cannot accept a newer endpoint"),
		Clients.AcceptConnection(ClientA, 10, ClientAReplacementPrimarySession));
	TestFalse(TEXT("The new generation cannot be accepted by the old primary session"),
		Clients.AcceptConnection(ClientA, 12, ClientAPrimarySession));
	TestFalse(TEXT("Rejected stale accepts leave the new route unaccepted"),
		Clients.IsHandshakeAccepted(ClientA));
	TestTrue(TEXT("Only the installed endpoint generation may be accepted"),
		Clients.AcceptConnection(ClientA, 12, ClientAReplacementPrimarySession));
	TestTrue(TEXT("The current route is accepted"), Clients.IsHandshakeAccepted(ClientA));
	TestFalse(TEXT("A stale generation cannot undo the current handshake"),
		Clients.UndoHandshake(ClientA, 10, ClientAReplacementPrimarySession));
	TestFalse(TEXT("A stale primary session cannot undo the current handshake"),
		Clients.UndoHandshake(ClientA, 12, ClientAPrimarySession));
	TestTrue(TEXT("Rejected stale undo commands preserve the accepted handshake"),
		Clients.IsHandshakeAccepted(ClientA));
	TestFalse(TEXT("A stale generation cannot destroy the current route"),
		Clients.Destroy(ClientA, 10, ClientAReplacementPrimarySession));
	TestFalse(TEXT("A stale primary session cannot destroy the current route"),
		Clients.Destroy(ClientA, 12, ClientAPrimarySession));
	TestTrue(TEXT("Rejected stale destroy commands preserve the replacement route"),
		Clients.Contains(ClientA) && Clients.OwnsRoute(
			ClientA, 12, ClientAReplacementPrimarySession));
	TestTrue(TEXT("The exact current route may be undone"),
		Clients.UndoHandshake(ClientA, 12, ClientAReplacementPrimarySession));
	TestFalse(TEXT("The exact undo clears the accepted handshake"),
		Clients.IsHandshakeAccepted(ClientA));
	TestTrue(TEXT("The exact current route may be accepted again"),
		Clients.AcceptConnection(ClientA, 12, ClientAReplacementPrimarySession));
	TestTrue(TEXT("The exact current route may be destroyed"),
		Clients.Destroy(ClientA, 12, ClientAReplacementPrimarySession));

	DestroyCurrentRoute(ClientA);
	DestroyCurrentRoute(ClientB);
	DestroyCurrentRoute(SameNatSibling);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_EndpointLifecycleTokens,
	"RepMultiThreads.WireCompat.RouterDispatch.EndpointLifecycleTokens",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_EndpointLifecycleTokens::RunTest(const FString&)
{
	constexpr PLAYER_UNIQUE_TYPE PlayerId = 0xCB007101D431ull;
	constexpr uint64 PrimaryA = 101;
	constexpr uint64 PrimaryB = 201;
	constexpr uint64 PrimaryC = 301;
	constexpr uint64 GenerationA = 10;
	constexpr uint64 GenerationB = 12;
	constexpr uint64 GenerationC = 13;
	const FGuid SecretA(1, 2, 3, 4);
	const FGuid SecretB(5, 6, 7, 8);
	const FGuid SecretC(9, 10, 11, 12);
	TUniquePtr<FTsRepCache> Cache = MakeUnique<FTsRepCache>();

	TestTrue(TEXT("Primary A registers"),
		Cache->RegisterPrimarySession(PlayerId, PrimaryA, SecretA));
	TestTrue(TEXT("Primary A's exact bootstrap credential validates"),
		Cache->ValidateEndpointBootstrapSecret(PlayerId, PrimaryA, SecretA));
	TestFalse(TEXT("A wrong bootstrap credential fails closed"),
		Cache->ValidateEndpointBootstrapSecret(PlayerId, PrimaryA, SecretB));
	TestTrue(TEXT("Primary A publishes its endpoint generation"),
		Cache->TryPublishEndpointRoute(PlayerId, PrimaryA, GenerationA));
	TestTrue(TEXT("Primary B atomically replaces the active primary"),
		Cache->RegisterPrimarySession(PlayerId, PrimaryB, SecretB));
	TestFalse(TEXT("Replacement rotates the bootstrap credential"),
		Cache->ValidateEndpointBootstrapSecret(PlayerId, PrimaryA, SecretA));
	TestTrue(TEXT("The replacement credential validates only with its token"),
		Cache->ValidateEndpointBootstrapSecret(PlayerId, PrimaryB, SecretB));
	TestTrue(TEXT("Primary B publishes a newer endpoint generation"),
		Cache->TryPublishEndpointRoute(PlayerId, PrimaryB, GenerationB));

	TestFalse(TEXT("Cleanup from primary A cannot retire primary B"),
		Cache->BeginPrimarySessionCleanup(PlayerId, PrimaryA));
	TestFalse(TEXT("The old route pair cannot remove the replacement"),
		Cache->BeginEndpointRouteRemoval(PlayerId, GenerationA, PrimaryA));
	TestFalse(TEXT("The new generation with the old primary cannot remove the replacement"),
		Cache->BeginEndpointRouteRemoval(PlayerId, GenerationB, PrimaryA));
	TestFalse(TEXT("The old generation with the new primary cannot remove the replacement"),
		Cache->BeginEndpointRouteRemoval(PlayerId, GenerationA, PrimaryB));
	TestTrue(TEXT("Primary B remains the active primary after stale cleanup"),
		Cache->IsPrimarySessionActive(PlayerId, PrimaryB));
	TestTrue(TEXT("Primary B's exact endpoint route remains active"),
		Cache->IsEndpointRouteActive(PlayerId, GenerationB, PrimaryB));

	constexpr uint8 QueuedPayload = 0xA5;
	const FServerSideData QueuedFromA{
		PlayerId, EServerRawDataType::DataType_Global, &QueuedPayload,
		sizeof(QueuedPayload), 10, NO_NEED_RETRY, false, 0,
		GenerationA, PrimaryA};
	const FServerSideData QueuedFromB{
		PlayerId, EServerRawDataType::DataType_Global, &QueuedPayload,
		sizeof(QueuedPayload), 10, NO_NEED_RETRY, false, 0,
		GenerationB, PrimaryB};
	TestFalse(TEXT("Queued data stamped by primary A is stale after B takes over"),
		Cache->IsEndpointRouteActive(PlayerId, QueuedFromA.EndpointGeneration,
			QueuedFromA.PrimarySessionToken));
	TestTrue(TEXT("Queued data stamped by the current route remains deliverable"),
		Cache->IsEndpointRouteActive(PlayerId, QueuedFromB.EndpointGeneration,
			QueuedFromB.PrimarySessionToken));

	TestTrue(TEXT("The exact current route may enter removal"),
		Cache->BeginEndpointRouteRemoval(PlayerId, GenerationB, PrimaryB));
	TestTrue(TEXT("The exact current route is marked removing"),
		Cache->IsExactEndpointRouteRemoving(PlayerId, GenerationB, PrimaryB));
	int32 ExactLocalEffects = 0;
	int32 DeepCleanupEffects = 0;
	TestFalse(TEXT("A wrong cleanup stamp cannot alias B's exact tombstone"),
		Cache->TryExecuteEndpointRouteCleanup(
			PlayerId, GenerationB, PrimaryB, PrimaryA,
			[&](const uint64) { ++DeepCleanupEffects; }));
	TestTrue(TEXT("Deep cleanup may run while B remains the latest primary"),
		Cache->TryExecuteEndpointRouteCleanup(
			PlayerId, GenerationB, PrimaryB, PrimaryB,
			[&](const uint64 CleanupPrimarySessionToken)
			{
				if (CleanupPrimarySessionToken == PrimaryB)
				{
					++DeepCleanupEffects;
				}
			}));
	TestTrue(TEXT("The exact local teardown may also run"),
		Cache->TryExecuteExactEndpointRouteRemoving(
			PlayerId, GenerationB, PrimaryB,
			[&ExactLocalEffects]() { ++ExactLocalEffects; }));
	TestEqual(TEXT("The deep cleanup ran once"), DeepCleanupEffects, 1);
	TestEqual(TEXT("The exact local teardown ran once"), ExactLocalEffects, 1);

	TestTrue(TEXT("Primary C may reconnect while B's teardown commands are delayed"),
		Cache->RegisterPrimarySession(PlayerId, PrimaryC, SecretC));
	TestFalse(TEXT("Registering C revokes B's player-wide cleanup authority"),
		Cache->TryExecuteEndpointRouteCleanup(
			PlayerId, GenerationB, PrimaryB, PrimaryB,
			[&DeepCleanupEffects](const uint64) { ++DeepCleanupEffects; }));
	TestTrue(TEXT("B's exact local tombstone survives until C publishes a route"),
		Cache->TryExecuteExactEndpointRouteRemoving(
			PlayerId, GenerationB, PrimaryB,
			[&ExactLocalEffects]() { ++ExactLocalEffects; }));
	TestEqual(TEXT("No deep cleanup touched C's pre-route state"), DeepCleanupEffects, 1);
	TestEqual(TEXT("Only exact local removal remained authorized"), ExactLocalEffects, 2);
	TestTrue(TEXT("Primary C can publish over the predecessor tombstone"),
		Cache->TryPublishEndpointRoute(PlayerId, PrimaryC, GenerationC));
	TestFalse(TEXT("Publishing C's route invalidates B's exact local tombstone"),
		Cache->TryExecuteExactEndpointRouteRemoving(
			PlayerId, GenerationB, PrimaryB,
			[&ExactLocalEffects]() { ++ExactLocalEffects; }));
	TestEqual(TEXT("The superseded tombstone produced no side effect"),
		ExactLocalEffects, 2);
	TestTrue(TEXT("Primary C's route is active"),
		Cache->IsEndpointRouteActive(PlayerId, GenerationC, PrimaryC));
	TestTrue(TEXT("The same primary can publish a newer endpoint generation"),
		Cache->TryPublishEndpointRoute(PlayerId, PrimaryC, GenerationC + 1));
	TestFalse(TEXT("A same-primary rebind immediately invalidates the old route"),
		Cache->IsEndpointRouteActive(PlayerId, GenerationC, PrimaryC));
	TestTrue(TEXT("The same-primary replacement route is active"),
		Cache->IsEndpointRouteActive(PlayerId, GenerationC + 1, PrimaryC));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_FailedReplacementPrimaryCleanup,
	"RepMultiThreads.WireCompat.RouterDispatch.FailedReplacementPrimaryCleanup",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_FailedReplacementPrimaryCleanup::RunTest(const FString&)
{
	constexpr PLAYER_UNIQUE_TYPE PlayerId = 0xCB007101D433ull;
	constexpr uint64 PrimaryA = 501;
	constexpr uint64 PrimaryB = 601;
	constexpr uint64 PrimaryC = 701;
	constexpr uint64 GenerationA = 30;
	constexpr uint64 GenerationC = 31;
	const FGuid SecretA(21, 22, 23, 24);
	const FGuid SecretB(25, 26, 27, 28);
	const FGuid SecretC(29, 30, 31, 32);
	TUniquePtr<FTsRepCache> Cache = MakeUnique<FTsRepCache>();

	TestTrue(TEXT("Primary A registers"),
		Cache->RegisterPrimarySession(PlayerId, PrimaryA, SecretA));
	TestTrue(TEXT("Primary A publishes its endpoint route"),
		Cache->TryPublishEndpointRoute(PlayerId, PrimaryA, GenerationA));
	TestTrue(TEXT("Primary B replaces A before publishing its own endpoint"),
		Cache->RegisterPrimarySession(PlayerId, PrimaryB, SecretB));

	int32 ActiveRouteSideEffects = 0;
	TestFalse(TEXT("A cannot perform active-route work after B becomes latest"),
		Cache->TryExecuteEndpointRouteActive(
			PlayerId, GenerationA, PrimaryA,
			[&ActiveRouteSideEffects]() { ++ActiveRouteSideEffects; }));
	TestFalse(TEXT("B cannot authorize A's removal before B's primary cleanup"),
		Cache->BeginEndpointRouteRemovalForPrimaryCleanup(
			PlayerId, GenerationA, PrimaryA, PrimaryB));
	TestTrue(TEXT("Primary B begins cleanup without ever publishing a route"),
		Cache->BeginPrimarySessionCleanup(PlayerId, PrimaryB));
	TestFalse(TEXT("A stale cleanup token cannot authorize the displaced route"),
		Cache->BeginEndpointRouteRemovalForPrimaryCleanup(
			PlayerId, GenerationA, PrimaryA, PrimaryA));
	TestFalse(TEXT("A wrong endpoint generation cannot be tombstoned"),
		Cache->BeginEndpointRouteRemovalForPrimaryCleanup(
			PlayerId, GenerationA + 1, PrimaryA, PrimaryB));
	TestTrue(TEXT("Cleaned B atomically tombstones the exact local A route"),
		Cache->BeginEndpointRouteRemovalForPrimaryCleanup(
			PlayerId, GenerationA, PrimaryA, PrimaryB));
	TestTrue(TEXT("The displaced A route is now removable"),
		Cache->IsExactEndpointRouteRemoving(PlayerId, GenerationA, PrimaryA));
	TestFalse(TEXT("The tombstoned A route cannot regain active side effects"),
		Cache->TryExecuteEndpointRouteActive(
			PlayerId, GenerationA, PrimaryA,
			[&ActiveRouteSideEffects]() { ++ActiveRouteSideEffects; }));
	TestEqual(TEXT("No stale A active-route effect executed"),
		ActiveRouteSideEffects, 0);

	int32 RemovalEffects = 0;
	TestFalse(TEXT("A's old cleanup stamp cannot alias B's authority on the same route tuple"),
		Cache->TryExecuteEndpointRouteCleanup(
			PlayerId, GenerationA, PrimaryA, PrimaryA,
			[&](const uint64) { ++RemovalEffects; }));
	TestTrue(TEXT("B-authorized deep cleanup may drain for A's tombstone"),
		Cache->TryExecuteEndpointRouteCleanup(
			PlayerId, GenerationA, PrimaryA, PrimaryB,
			[&](const uint64 CleanupPrimarySessionToken)
			{
				if (CleanupPrimarySessionToken == PrimaryB)
				{
					++RemovalEffects;
				}
			}));
	TestEqual(TEXT("Only B-authorized cleanup executed"), RemovalEffects, 1);

	TestTrue(TEXT("Primary C may register while A's cleanup commands drain"),
		Cache->RegisterPrimarySession(PlayerId, PrimaryC, SecretC));
	TestFalse(TEXT("Registering C does not revive stale A active work"),
		Cache->TryExecuteEndpointRouteActive(
			PlayerId, GenerationA, PrimaryA,
			[&ActiveRouteSideEffects]() { ++ActiveRouteSideEffects; }));
	TestFalse(TEXT("Registering C revokes B's deep cleanup before C publishes"),
		Cache->TryExecuteEndpointRouteCleanup(
			PlayerId, GenerationA, PrimaryA, PrimaryB,
			[&RemovalEffects](const uint64) { ++RemovalEffects; }));
	TestTrue(TEXT("The exact local A tombstone may still retire A's registry entry"),
		Cache->TryExecuteExactEndpointRouteRemoving(
			PlayerId, GenerationA, PrimaryA,
			[]() {}));
	TestTrue(TEXT("Primary C publishes a replacement endpoint route"),
		Cache->TryPublishEndpointRoute(PlayerId, PrimaryC, GenerationC));
	TestFalse(TEXT("C's published route invalidates A's removal tombstone"),
		Cache->TryExecuteExactEndpointRouteRemoving(
			PlayerId, GenerationA, PrimaryA,
			[]() {}));
	TestEqual(TEXT("No stale A cleanup ran after C's publication"), RemovalEffects, 1);
	TestTrue(TEXT("C's exact route remains active"),
		Cache->IsEndpointRouteActive(PlayerId, GenerationC, PrimaryC));

	constexpr PLAYER_UNIQUE_TYPE RacedPlayerId = PlayerId + 1;
	constexpr uint64 RacedGenerationA = 40;
	constexpr uint64 RacedGenerationC = 41;
	TestTrue(TEXT("The race fixture registers primary A"),
		Cache->RegisterPrimarySession(RacedPlayerId, PrimaryA, SecretA));
	TestTrue(TEXT("The race fixture publishes A's route"),
		Cache->TryPublishEndpointRoute(RacedPlayerId, PrimaryA, RacedGenerationA));
	TestTrue(TEXT("The race fixture registers primary B"),
		Cache->RegisterPrimarySession(RacedPlayerId, PrimaryB, SecretB));
	TestTrue(TEXT("The race fixture cleans B before endpoint publication"),
		Cache->BeginPrimarySessionCleanup(RacedPlayerId, PrimaryB));
	TestTrue(TEXT("Primary C wins before B's queued cleanup reaches the rep thread"),
		Cache->RegisterPrimarySession(RacedPlayerId, PrimaryC, SecretC));
	TestFalse(TEXT("B can no longer authorize A's tombstone after C wins"),
		Cache->BeginEndpointRouteRemovalForPrimaryCleanup(
			RacedPlayerId, RacedGenerationA, PrimaryA, PrimaryB));
	TestFalse(TEXT("A still cannot perform active work during the race"),
		Cache->TryExecuteEndpointRouteActive(
			RacedPlayerId, RacedGenerationA, PrimaryA,
			[&ActiveRouteSideEffects]() { ++ActiveRouteSideEffects; }));
	TestTrue(TEXT("The race winner can publish its endpoint normally"),
		Cache->TryPublishEndpointRoute(
			RacedPlayerId, PrimaryC, RacedGenerationC));
	TestTrue(TEXT("The race winner's endpoint remains active"),
		Cache->IsEndpointRouteActive(
			RacedPlayerId, RacedGenerationC, PrimaryC));

	// A's endpoint removal can win before failed replacement B's game-thread disconnect reaches
	// Main. B must still be able to retire its pre-route state without retargeting A's tombstone;
	// once C registers, both A's old deep commands and B's no-route lease are revoked.
	constexpr PLAYER_UNIQUE_TYPE TombstonedPlayerId = PlayerId + 2;
	constexpr uint64 TombstonedGenerationA = 50;
	TestTrue(TEXT("The tombstone fixture registers primary A"),
		Cache->RegisterPrimarySession(TombstonedPlayerId, PrimaryA, SecretA));
	TestTrue(TEXT("The tombstone fixture publishes A's endpoint"),
		Cache->TryPublishEndpointRoute(
			TombstonedPlayerId, PrimaryA, TombstonedGenerationA));
	TestTrue(TEXT("A's endpoint removal begins before replacement B arrives"),
		Cache->BeginEndpointRouteRemoval(
			TombstonedPlayerId, TombstonedGenerationA, PrimaryA));
	TestTrue(TEXT("Replacement B registers over A's existing tombstone"),
		Cache->RegisterPrimarySession(TombstonedPlayerId, PrimaryB, SecretB));
	int32 ReplacementPreRouteState = 0;
	TestTrue(TEXT("B can build primary-scoped state before publishing an endpoint"),
		Cache->TryExecuteTargetedRPCSession(
			TombstonedPlayerId, 0, PrimaryB,
			[&](const uint64, const bool) { ++ReplacementPreRouteState; }));
	TestFalse(TEXT("A's command-stamped cleanup cannot touch B's pre-route state"),
		Cache->TryExecuteEndpointRouteCleanup(
			TombstonedPlayerId, TombstonedGenerationA,
			PrimaryA, PrimaryA,
			[&](const uint64) { ReplacementPreRouteState = 0; }));
	TestFalse(TEXT("B's zero-route cleanup lease is unavailable while B is active"),
		Cache->TryExecuteEndpointRouteCleanup(
			TombstonedPlayerId, 0, 0, PrimaryB,
			[&](const uint64) { ReplacementPreRouteState = 0; }));
	TestTrue(TEXT("Failed replacement B becomes inactive"),
		Cache->BeginPrimarySessionCleanup(TombstonedPlayerId, PrimaryB));
	TestTrue(TEXT("The async-effect validator recognizes B's zero-route lease"),
		Cache->IsEndpointRouteCleanupAuthorized(
			TombstonedPlayerId, 0, 0, PrimaryB));
	TestTrue(TEXT("B's independent zero-route lease cleans its pre-route state"),
		Cache->TryExecuteEndpointRouteCleanup(
			TombstonedPlayerId, 0, 0, PrimaryB,
			[&](const uint64 CleanupPrimarySessionToken)
			{
				if (CleanupPrimarySessionToken == PrimaryB)
				{
					ReplacementPreRouteState = 0;
				}
			}));
	TestEqual(TEXT("B's pre-route state was retired"), ReplacementPreRouteState, 0);
	TestTrue(TEXT("Primary C registers before a delayed duplicate B cleanup"),
		Cache->RegisterPrimarySession(TombstonedPlayerId, PrimaryC, SecretC));
	TestFalse(TEXT("The async-effect validator also revokes B when C registers"),
		Cache->IsEndpointRouteCleanupAuthorized(
			TombstonedPlayerId, 0, 0, PrimaryB));
	int32 SuccessorPreRouteState = 1;
	TestFalse(TEXT("C registration revokes B's zero-route cleanup lease"),
		Cache->TryExecuteEndpointRouteCleanup(
			TombstonedPlayerId, 0, 0, PrimaryB,
			[&](const uint64) { SuccessorPreRouteState = 0; }));
	TestEqual(TEXT("Delayed B cleanup cannot erase C's pre-route state"),
		SuccessorPreRouteState, 1);
	TestTrue(TEXT("A's exact local tombstone remains independently removable"),
		Cache->TryExecuteExactEndpointRouteRemoving(
			TombstonedPlayerId, TombstonedGenerationA, PrimaryA,
			[]() {}));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_TargetedRPCPreRouteBinding,
	"RepMultiThreads.WireCompat.RouterDispatch.TargetedRPCPreRouteBinding",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_TargetedRPCPreRouteBinding::RunTest(const FString&)
{
	constexpr PLAYER_UNIQUE_TYPE PlayerId = 0xCB007101D432ull;
	constexpr uint64 PrimarySession = 401;
	constexpr uint64 EndpointGenerationA = 20;
	constexpr uint64 EndpointGenerationB = 21;
	const FGuid Secret(13, 14, 15, 16);
	TUniquePtr<FTsRepCache> Cache = MakeUnique<FTsRepCache>();

	TestTrue(TEXT("The primary session registers before its secondary endpoint"),
		Cache->RegisterPrimarySession(PlayerId, PrimarySession, Secret));
	int32 SideEffects = 0;
	TestTrue(TEXT("A targeted RPC may execute while its exact primary is awaiting an endpoint"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, 0, PrimarySession,
			[&](const uint64 ResolvedGeneration, const bool bAllowPromotion)
			{
				TestEqual(TEXT("Pre-route work remains generation zero"), ResolvedGeneration, 0ull);
				TestTrue(TEXT("Pre-route work may promote into the first route"), bAllowPromotion);
				++SideEffects;
			}));
	TestFalse(TEXT("A different primary token cannot execute pre-route work"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, 0, PrimarySession + 1,
			[&](const uint64, const bool) { ++SideEffects; }));
	TestEqual(TEXT("Only the exact pre-route primary executed"), SideEffects, 1);

	TestTrue(TEXT("The primary publishes its first endpoint route"),
		Cache->TryPublishEndpointRoute(
			PlayerId, PrimarySession, EndpointGenerationA));
	TestTrue(TEXT("A queued pre-route RPC crosses first-route publication"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, 0, PrimarySession,
			[&](const uint64 ResolvedGeneration, const bool bAllowPromotion)
			{
				TestEqual(TEXT("Publication resolves the queued RPC to the first route"),
					ResolvedGeneration, EndpointGenerationA);
				TestTrue(TEXT("First publication permits archive promotion"), bAllowPromotion);
				++SideEffects;
			}));
	TestEqual(TEXT("The queued pre-route RPC was retained"), SideEffects, 2);

	TestTrue(TEXT("The same primary publishes a replacement endpoint generation"),
		Cache->TryPublishEndpointRoute(
			PlayerId, PrimarySession, EndpointGenerationB));
	TestFalse(TEXT("A pre-route RPC remains stale after a same-primary rebind"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, 0, PrimarySession,
			[&](const uint64, const bool) { ++SideEffects; }));
	TestTrue(TEXT("Work captured for the replacement generation remains valid"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, EndpointGenerationB, PrimarySession,
			[&](const uint64 ResolvedGeneration, const bool bAllowPromotion)
			{
				TestEqual(TEXT("The new route resolves exactly"),
					ResolvedGeneration, EndpointGenerationB);
				TestFalse(TEXT("A rebind cannot promote pre-route archive data"), bAllowPromotion);
				++SideEffects;
			}));
	TestEqual(TEXT("Only the exact replacement-route work ran"), SideEffects, 3);

	const FGuid ReplacementSecret(17, 18, 19, 20);
	TestTrue(TEXT("A replacement primary registers with a fresh pre-route window"),
		Cache->RegisterPrimarySession(
			PlayerId, PrimarySession + 1, ReplacementSecret));
	TestTrue(TEXT("The replacement primary may enqueue work before publishing its own route"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, 0, PrimarySession + 1,
			[&](const uint64 ResolvedGeneration, const bool)
			{
				TestEqual(TEXT("The replacement opens a fresh pre-route generation"),
					ResolvedGeneration, 0ull);
				++SideEffects;
			}));
	TestEqual(TEXT("A predecessor route does not close the replacement primary's pre-route window"),
		SideEffects, 4);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_TargetedRPCPreRouteArchiveOwnership,
	"RepMultiThreads.WireCompat.RouterDispatch.TargetedRPCPreRouteArchiveOwnership",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_TargetedRPCPreRouteArchiveOwnership::RunTest(
	const FString&)
{
	constexpr PLAYER_UNIQUE_TYPE PlayerId = 0xCB007101D433ull;
	constexpr uint64 PrimaryA = 501;
	constexpr uint64 PrimaryB = 502;
	constexpr uint64 EndpointGenerationB1 = 30;
	constexpr uint64 EndpointGenerationB2 = 31;
	const FGuid SecretA(21, 22, 23, 24);
	const FGuid SecretB(25, 26, 27, 28);
	TUniquePtr<FTsRepCache> Cache = MakeUnique<FTsRepCache>();
	FTsRPCArchivePrimarySessionBinding ArchiveBinding;
	TArray<uint16> ArchivedMessageIds;
	auto PrepareArchiveForRoute =
		[&](const uint64 PrimarySessionToken, const uint64 EndpointGeneration,
			const bool bAllowPreRoutePromotion)
		{
			return ArchiveBinding.PrepareForRoute(
				PrimarySessionToken,
				EndpointGeneration,
				bAllowPreRoutePromotion,
				[&ArchivedMessageIds]() { ArchivedMessageIds.Reset(); });
		};

	TestTrue(TEXT("The first primary registers before publishing an endpoint"),
		Cache->RegisterPrimarySession(PlayerId, PrimaryA, SecretA));
	TestTrue(TEXT("The first primary archives a zero-generation targeted RPC"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, 0, PrimaryA,
			[&](const uint64 ResolvedGeneration, const bool bAllowPromotion)
			{
				PrepareArchiveForRoute(PrimaryA, ResolvedGeneration, bAllowPromotion);
				ArchivedMessageIds.Add(0xA1);
			}));
	TestEqual(TEXT("The pre-route archive contains the first primary's RPC"),
		ArchivedMessageIds.Num(), 1);
	TestTrue(TEXT("The first primary owns the archive"),
		ArchiveBinding.IsOwnedBy(PrimaryA, 0));

	TestTrue(TEXT("Cleanup retires the first primary before it publishes any endpoint"),
		Cache->BeginPrimarySessionCleanup(PlayerId, PrimaryA));
	TestFalse(TEXT("A delayed first-primary RPC cannot append after cleanup"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, 0, PrimaryA,
			[&ArchivedMessageIds](const uint64, const bool)
			{
				ArchivedMessageIds.Add(0xA2);
			}));
	TestEqual(TEXT("The retired archive remains identifiable until a replacement reaches this worker"),
		ArchivedMessageIds.Num(), 1);
	TestTrue(TEXT("A replacement primary registers for the same player id"),
		Cache->RegisterPrimarySession(PlayerId, PrimaryB, SecretB));
	TestTrue(TEXT("The replacement archives work before endpoint publication"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, 0, PrimaryB,
			[&](const uint64 ResolvedGeneration, const bool bAllowPromotion)
			{
				PrepareArchiveForRoute(PrimaryB, ResolvedGeneration, bAllowPromotion);
				ArchivedMessageIds.Add(0xB0);
			}));
	TestEqual(TEXT("Preparing B discarded A and retained B's pre-route RPC"),
		ArchivedMessageIds.Num(), 1);
	TestTrue(TEXT("Failed B cleanup could clear B's own pre-route archive"),
		ArchiveBinding.CanResetForCleanup(PrimaryA, 29, PrimaryB));
	TestTrue(TEXT("The replacement primary publishes its first endpoint"),
		Cache->TryPublishEndpointRoute(
			PlayerId, PrimaryB, EndpointGenerationB1));
	TestFalse(TEXT("Worker Add promotes B's pre-route archive without clearing it"),
		PrepareArchiveForRoute(PrimaryB, EndpointGenerationB1, true));
	TestEqual(TEXT("The pre-route RPC survived Add-after-archive ordering"),
		ArchivedMessageIds.Num(), 1);
	TestTrue(TEXT("The archive is now owned by B's first endpoint"),
		ArchiveBinding.IsOwnedBy(PrimaryB, EndpointGenerationB1));

	TestTrue(TEXT("A queued generation-zero RPC also survives publish-before-drain ordering"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, 0, PrimaryB,
			[&](const uint64 ResolvedGeneration, const bool bAllowPromotion)
			{
				PrepareArchiveForRoute(PrimaryB, ResolvedGeneration, bAllowPromotion);
				ArchivedMessageIds.Add(0xB1);
			}));
	TestEqual(TEXT("Both first-route RPC orderings were retained"),
		ArchivedMessageIds.Num(), 2);

	TestTrue(TEXT("B publishes a same-primary replacement endpoint"),
		Cache->TryPublishEndpointRoute(
			PlayerId, PrimaryB, EndpointGenerationB2));
	TestTrue(TEXT("A new-generation RPC may archive before worker Add"),
		Cache->TryExecuteTargetedRPCSession(
			PlayerId, EndpointGenerationB2, PrimaryB,
			[&](const uint64 ResolvedGeneration, const bool bAllowPromotion)
			{
				PrepareArchiveForRoute(PrimaryB, ResolvedGeneration, bAllowPromotion);
				ArchivedMessageIds.Add(0xB2);
			}));
	TestEqual(TEXT("The new route discarded both old-route records"),
		ArchivedMessageIds.Num(), 1);
	TestFalse(TEXT("Worker Add does not clear an already-archived new-generation RPC"),
		PrepareArchiveForRoute(PrimaryB, EndpointGenerationB2, false));
	TestEqual(TEXT("The early new-generation RPC survived worker Add"),
		ArchivedMessageIds.Num(), 1);
	TestFalse(TEXT("Delayed same-primary generation-zero work cannot downgrade the route binding"),
		PrepareArchiveForRoute(PrimaryB, 0, true));
	TestTrue(TEXT("The nonzero route owner remains monotonic after the delayed zero-generation prepare"),
		ArchiveBinding.IsOwnedBy(PrimaryB, EndpointGenerationB2));
	TestEqual(TEXT("The delayed zero-generation prepare did not clear the current archive"),
		ArchivedMessageIds.Num(), 1);
	TestFalse(TEXT("The old same-token route cannot clear the new-generation archive"),
		ArchiveBinding.CanResetForCleanup(
			PrimaryB, EndpointGenerationB1, PrimaryB));
	TestFalse(TEXT("A predecessor primary cannot clear B's archive"),
		ArchiveBinding.CanResetForCleanup(PrimaryA, 29, PrimaryA));
	TestTrue(TEXT("B's exact current route may clear its own archive"),
		ArchiveBinding.CanResetForCleanup(
			PrimaryB, EndpointGenerationB2, PrimaryB));
	FTsRPCArchivePrimarySessionBinding PredecessorOnlyBinding;
	PredecessorOnlyBinding.PrepareForRoute(
		PrimaryA, EndpointGenerationB1, false, []() {});
	TestTrue(TEXT("A zero-route B cleanup may retire an older A archive under its outer lease"),
		PredecessorOnlyBinding.CanResetForCleanup(0, 0, PrimaryB));

	// The binding check is intentionally stricter than the global lifecycle lease. A binding mismatch
	// can arise from delayed worker-local state, but once the lifecycle gate authorizes cleanup it is
	// necessarily stale: registering a successor would revoke this effect before it executes.
	FTsRPCArchivePrimarySessionBinding MismatchedWorkerBinding;
	MismatchedWorkerBinding.PrepareForRoute(
		PrimaryA, EndpointGenerationB1, false, []() {});
	TestFalse(TEXT("A mismatched worker binding does not directly match B's current route"),
		MismatchedWorkerBinding.CanResetForCleanup(
			PrimaryB, EndpointGenerationB2, PrimaryB));
	TestTrue(TEXT("B's current endpoint begins removal"),
		Cache->BeginEndpointRouteRemoval(
			PlayerId, EndpointGenerationB2, PrimaryB));
	TUniquePtr<FTsRepRunnable> RPCWorker = MakeUnique<FTsRepRunnable>();
	TSharedPtr<FTsRepRPCArchive> StaleArchive = MakeShared<FTsRepRPCArchive>();
	StaleArchive->DataListMap.AddDefaulted();
	RPCWorker->TsRPCArchiveList_PlayerSpecify.Add(PlayerId, StaleArchive);
	RPCWorker->TsRPCArchivePrimarySessionBindings.Add(
		PlayerId, MismatchedWorkerBinding);
	TestTrue(TEXT("The worker starts with a stale player RPC archive"),
		RPCWorker->TsRPCArchiveList_PlayerSpecify.Contains(PlayerId));
	TestTrue(TEXT("The worker starts with a mismatched archive binding"),
		RPCWorker->TsRPCArchivePrimarySessionBindings.Contains(PlayerId));
	TestTrue(TEXT("The lifecycle-authorized cleanup still retires stale worker state"),
		Cache->TryExecuteEndpointRouteCleanup(
			PlayerId, EndpointGenerationB2, PrimaryB, PrimaryB,
			[&](const uint64 AuthorizedCleanupPrimarySessionToken)
			{
				RPCWorker->ResetPlayerRouteBoundRPCStateForCleanup(
					PlayerId,
					EndpointGenerationB2,
					PrimaryB,
					AuthorizedCleanupPrimarySessionToken);
			}));
	TestFalse(TEXT("The production cleanup removed the stale player RPC archive"),
		RPCWorker->TsRPCArchiveList_PlayerSpecify.Contains(PlayerId));
	TestFalse(TEXT("The production cleanup removed the mismatched binding"),
		RPCWorker->TsRPCArchivePrimarySessionBindings.Contains(PlayerId));
	TestEqual(TEXT("The production cleanup cleared retained RPC records"),
		StaleArchive->GetDataListCount(), static_cast<SIZE_T>(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_UniversalRecordValidation,
	"RepMultiThreads.WireCompat.RouterDispatch.UniversalRecordValidation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_UniversalRecordValidation::RunTest(const FString&)
{
	const TArray<uint8> ClientRecord = BuildUniversalRecord(RouterTransfer_ClientMessage);
	const TArray<uint8> TravelRecord = BuildUniversalRecord(RouterTransfer_PlayerTravel);
	TestTrue(TEXT("A complete client-message record is accepted"),
		TsRepWireCompat::ValidateUniversalRecord(ClientRecord.GetData(), ClientRecord.Num()));
	TestTrue(TEXT("A complete player-travel record is accepted"),
		TsRepWireCompat::ValidateUniversalRecord(TravelRecord.GetData(), TravelRecord.Num()));

	TestFalse(TEXT("A client-message record without priority is rejected"),
		TsRepWireCompat::ValidateUniversalRecord(ClientRecord.GetData(), ClientRecord.Num() - 1));
	TestFalse(TEXT("A player-travel record without MsgId is rejected"),
		TsRepWireCompat::ValidateUniversalRecord(TravelRecord.GetData(), TravelRecord.Num() - sizeof(uint16)));
	TestFalse(TEXT("A record shorter than the common header is rejected"),
		TsRepWireCompat::ValidateUniversalRecord(
			ClientRecord.GetData(), TsRepWireCompat::UniversalRecordHeaderBytes - 1));
	TestFalse(TEXT("A null record is rejected"),
		TsRepWireCompat::ValidateUniversalRecord(nullptr, ClientRecord.Num()));

	TArray<uint8> UnknownRecord = BuildUniversalRecord(RouterTransfer_ObjData);
	UnknownRecord[0] = 0xFF;
	TestFalse(TEXT("An unknown transfer type is rejected"),
		TsRepWireCompat::ValidateUniversalRecord(UnknownRecord.GetData(), UnknownRecord.Num()));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_UniversalBatchLimits,
	"RepMultiThreads.WireCompat.RouterDispatch.UniversalBatchLimits",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_UniversalBatchLimits::RunTest(const FString&)
{
	TArray<TArray<uint8>> MaxRecordSet;
	for (uint16 RecordIndex = 0; RecordIndex < TsRepWireCompat::UniversalBatchMaxRecords; ++RecordIndex)
	{
		MaxRecordSet.Add(BuildUniversalRecord(RouterTransfer_ObjData));
	}
	const TArray<uint8> MaxRecordsDatagram = BuildUniversalBatchDatagram(MaxRecordSet);
	TsRepWireCompat::FValidatedSlaveMessage Validated;
	TestTrue(TEXT("The exact record-count limit is accepted"),
		ValidateSlaveDatagram(MaxRecordsDatagram, Validated));
	TestEqual(TEXT("The production validator returns the record count"),
		Validated.BatchRecordCount, TsRepWireCompat::UniversalBatchMaxRecords);

	FTsRepReader BatchReader(MaxRecordsDatagram.GetData(), MaxRecordsDatagram.Num(), false);
	BatchReader.Jump(TsRepRouterProtocol::SlavePrefixBytes);
	const SIZE_T BatchBytesBeforeValidation = BatchReader.GetSizeLeft();
	uint16 DirectRecordCount = 0;
	TestTrue(TEXT("Direct batch validation accepts the boundary record count"),
		TsRepWireCompat::ValidateUniversalBatch(
			BatchReader,
			MaxRecordsDatagram.Num(),
			DirectRecordCount));
	TestEqual(TEXT("Direct batch validation returns the record count"),
		DirectRecordCount, TsRepWireCompat::UniversalBatchMaxRecords);
	TestEqual(TEXT("Batch validation leaves the dispatch reader untouched"),
		BatchReader.GetSizeLeft(), BatchBytesBeforeValidation);

	MaxRecordSet.Add(BuildUniversalRecord(RouterTransfer_ClientMessage));
	const TArray<uint8> TooManyRecordsDatagram = BuildUniversalBatchDatagram(MaxRecordSet);
	Validated = TsRepWireCompat::FValidatedSlaveMessage{ 99, 99, 99 };
	TestFalse(TEXT("One record above the fixed limit is rejected"),
		ValidateSlaveDatagram(TooManyRecordsDatagram, Validated));
	TestEqual(TEXT("Rejected input cannot expose a partial DSPort"), Validated.DSPort, static_cast<uint16>(0));
	TestEqual(TEXT("Rejected input cannot expose a partial record count"),
		Validated.BatchRecordCount, static_cast<uint16>(0));

	TArray<TArray<uint8>> ByteLimitRecords;
	ByteLimitRecords.Add(BuildUniversalRecord(RouterTransfer_ClientMessage));
	const TArray<uint8> MinimumSecondRecord = BuildUniversalRecord(RouterTransfer_ClientMessage);
	const int32 FixedBytes = static_cast<int32>(TsRepWireCompat::UniversalBatchOuterPrefixBytes) +
		static_cast<int32>(sizeof(uint16)) + 2 * static_cast<int32>(sizeof(uint16)) +
		ByteLimitRecords[0].Num() + MinimumSecondRecord.Num();
	const int32 PaddingBytes = static_cast<int32>(TsRepWireCompat::UniversalBatchMaxDatagramBytes) - FixedBytes;
	TestTrue(TEXT("The exact byte-limit test has non-negative padding"), PaddingBytes >= 0);
	ByteLimitRecords.Add(BuildUniversalRecord(RouterTransfer_ClientMessage, PaddingBytes));
	TArray<uint8> ByteLimitDatagram = BuildUniversalBatchDatagram(ByteLimitRecords);
	TestEqual(TEXT("The boundary datagram is exactly the protocol maximum"),
		ByteLimitDatagram.Num(), static_cast<int32>(TsRepWireCompat::UniversalBatchMaxDatagramBytes));
	TestTrue(TEXT("The exact byte limit is accepted"), ValidateSlaveDatagram(ByteLimitDatagram, Validated));

	ByteLimitDatagram.Add(0);
	TestFalse(TEXT("One byte above the fixed datagram limit is rejected"),
		ValidateSlaveDatagram(ByteLimitDatagram, Validated));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_UniversalBatchMalformed,
	"RepMultiThreads.WireCompat.RouterDispatch.UniversalBatchMalformed",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_UniversalBatchMalformed::RunTest(const FString&)
{
	TArray<TArray<uint8>> Records;
	Records.Add(BuildUniversalRecord(RouterTransfer_ClientMessage));
	Records.Add(BuildUniversalRecord(RouterTransfer_PlayerTravel));
	const TArray<uint8> ValidDatagram = BuildUniversalBatchDatagram(Records);
	TsRepWireCompat::FValidatedSlaveMessage Validated;
	TestTrue(TEXT("The mixed valid batch is accepted"), ValidateSlaveDatagram(ValidDatagram, Validated));

	const TArray<TArray<uint8>> NoRecords;
	TestFalse(TEXT("A batch declaring zero records is rejected"),
		ValidateSlaveDatagram(BuildUniversalBatchDatagram(NoRecords, 0), Validated));
	TArray<TArray<uint8>> OneRecord;
	OneRecord.Add(Records[0]);
	TestFalse(TEXT("A batch declaring one record is rejected"),
		ValidateSlaveDatagram(BuildUniversalBatchDatagram(OneRecord), Validated));
	TestFalse(TEXT("A record whose declared size exceeds its bytes is rejected"),
		ValidateSlaveDatagram(BuildUniversalBatchDatagram(Records, INDEX_NONE, 1), Validated));
	TestFalse(TEXT("A complete batch with a trailing byte is rejected"),
		ValidateSlaveDatagram(BuildUniversalBatchDatagram(Records, INDEX_NONE, 0, 1), Validated));

	for (int32 ChoppedBytes = 1; ChoppedBytes <= 3; ++ChoppedBytes)
	{
		TArray<uint8> Truncated = ValidDatagram;
		Truncated.SetNum(Truncated.Num() - ChoppedBytes, EAllowShrinking::No);
		TestFalse(*FString::Printf(TEXT("Batch truncated by %d byte(s) is rejected"), ChoppedBytes),
			ValidateSlaveDatagram(Truncated, Validated));
	}

	TArray<TArray<uint8>> UnknownRecords = Records;
	UnknownRecords[1][0] = 0xFF;
	TestFalse(TEXT("A batch containing an unknown transfer type is rejected atomically"),
		ValidateSlaveDatagram(BuildUniversalBatchDatagram(UnknownRecords), Validated));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_SlavePayloadValidation,
	"RepMultiThreads.WireCompat.RouterDispatch.SlavePayloadValidation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_SlavePayloadValidation::RunTest(const FString&)
{
	FTsRepWriter HeartbeatWriter;
	TsRepRouterProtocol::WriteSlaveHeader(HeartbeatWriter, RouterMsg_SlaveHeartbeat,
		1001, 9528, FGuid(1, 2, 3, 4), FGuid(5, 6, 7, 8));
	HeartbeatWriter << static_cast<uint64>(123);
	HeartbeatWriter << static_cast<uint16>(10);
	TArray<uint8> Heartbeat = CopyWriterBuffer(HeartbeatWriter);
	TsRepWireCompat::FValidatedSlaveMessage Validated;
	TestTrue(TEXT("An exact heartbeat body is accepted"), ValidateSlaveDatagram(Heartbeat, Validated));
	TestEqual(TEXT("Heartbeat DSPort is returned"), Validated.DSPort, static_cast<uint16>(1001));
	TestEqual(TEXT("Heartbeat slave port is returned"), Validated.SlavePort, static_cast<uint16>(9528));

	Heartbeat.SetNum(Heartbeat.Num() - 1, EAllowShrinking::No);
	TestFalse(TEXT("A truncated heartbeat is rejected before state mutation"),
		ValidateSlaveDatagram(Heartbeat, Validated));

	FTsRepWriter LegacyWriter;
	TsRepRouterProtocol::WriteSlaveHeader(LegacyWriter, RouterMsg_SlaveUniversalData,
		1001, 9528, FGuid(1, 2, 3, 4), FGuid(5, 6, 7, 8));
	const TArray<uint8> LegacyRecord = BuildUniversalRecord(RouterTransfer_ClientMessage);
	LegacyWriter.CopyFrom(LegacyRecord.GetData(), LegacyRecord.Num());
	TestTrue(TEXT("The negotiated single-record fallback remains accepted"),
		ValidateSlaveDatagram(CopyWriterBuffer(LegacyWriter), Validated));

	FTsRepReader LegacyPayloadReader(LegacyWriter.GetBuffer(), LegacyWriter.GetDataSize(), false);
	ERouterMsgType LegacyType = RouterMsg_SlaveHeartbeat;
	LegacyPayloadReader << LegacyType;
	TestFalse(TEXT("A mismatched full-datagram byte count is rejected"),
		TsRepWireCompat::ValidateSlaveMessagePayload(
			LegacyType,
			LegacyPayloadReader,
			LegacyWriter.GetDataSize() + 1,
			Validated));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_MixedVersionSafeDefault,
	"RepMultiThreads.WireCompat.RouterDispatch.MixedVersionSafeDefault",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_MixedVersionSafeDefault::RunTest(const FString&)
{
	TestFalse(TEXT("The new wire type stays disabled until rollout explicitly enables it"),
		TsRepWireCompat::UniversalBatchDefaultEnabled);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterQueue_ClientAdmissionLimits,
	"RepMultiThreads.WireCompat.RouterQueue.ClientAdmissionLimits",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterQueue_ClientAdmissionLimits::RunTest(const FString&)
{
	using namespace TsRepRouterQueuePolicy;
	TestTrue(TEXT("A payload below every limit is accepted"),
		EvaluateClientQueueAdmission(7, 700, 100, 8, 800, 101) == EClientQueueAdmission::Accepted);
	TestTrue(TEXT("The exact message-count cap rejects the next payload"),
		EvaluateClientQueueAdmission(8, 0, 1, 8, 800, 101) == EClientQueueAdmission::MessageLimit);
	TestTrue(TEXT("Filling the payload-byte cap exactly is accepted"),
		EvaluateClientQueueAdmission(0, 700, 100, 8, 800, 101) == EClientQueueAdmission::Accepted);
	TestTrue(TEXT("One byte above the payload-byte cap is rejected"),
		EvaluateClientQueueAdmission(0, 700, 101, 8, 800, 102) == EClientQueueAdmission::ByteLimit);
	TestTrue(TEXT("A payload equal to the exclusive send-buffer limit is rejected"),
		EvaluateClientQueueAdmission(0, 0, 100, 8, 800, 100) == EClientQueueAdmission::InvalidPayload);
	TestTrue(TEXT("An empty datagram is rejected at admission"),
		EvaluateClientQueueAdmission(0, 0, 0, 8, 800, 100) == EClientQueueAdmission::InvalidPayload);
	TestTrue(TEXT("Signed client payload accounting overflow is rejected"),
		EvaluateClientQueueAdmission(0, MAX_int64 - 5, 10, 8, 0, 100) == EClientQueueAdmission::ByteLimit);
	TestTrue(TEXT("Non-positive client aggregate limits disable those caps"),
		EvaluateClientQueueAdmission(MAX_int32, MAX_int32, 10, 0, 0, 100) == EClientQueueAdmission::Accepted);

	TestTrue(TEXT("Low priority can fill the last unreserved message slot"),
		EvaluatePriorityClientQueueAdmission(5, 0, 1, 8, 800, 101, false, 2, 0) ==
			EClientQueueAdmission::Accepted);
	TestTrue(TEXT("Low priority cannot consume a high-priority reserved message slot"),
		EvaluatePriorityClientQueueAdmission(6, 0, 1, 8, 800, 101, false, 2, 0) ==
			EClientQueueAdmission::HighPriorityMessageReservation);
	TestTrue(TEXT("High priority retains access to the full message cap"),
		EvaluatePriorityClientQueueAdmission(7, 0, 1, 8, 800, 101, true, 2, 0) ==
			EClientQueueAdmission::Accepted);
	TestTrue(TEXT("Low priority can fill the unreserved payload-byte slice exactly"),
		EvaluatePriorityClientQueueAdmission(0, 500, 100, 8, 800, 101, false, 0, 200) ==
			EClientQueueAdmission::Accepted);
	TestTrue(TEXT("Low priority cannot consume a high-priority reserved payload byte"),
		EvaluatePriorityClientQueueAdmission(0, 500, 101, 8, 800, 102, false, 0, 200) ==
			EClientQueueAdmission::HighPriorityByteReservation);
	TestTrue(TEXT("High priority retains access to the full payload-byte cap"),
		EvaluatePriorityClientQueueAdmission(0, 700, 100, 8, 800, 101, true, 0, 200) ==
			EClientQueueAdmission::Accepted);
	TestTrue(TEXT("A message reservation at least as large as the cap reserves every slot"),
		EvaluatePriorityClientQueueAdmission(0, 0, 1, 8, 800, 101, false, 8, 0) ==
			EClientQueueAdmission::HighPriorityMessageReservation);
	TestTrue(TEXT("A byte reservation at least as large as the cap reserves every byte"),
		EvaluatePriorityClientQueueAdmission(0, 0, 1, 8, 800, 101, false, 0, 800) ==
			EClientQueueAdmission::HighPriorityByteReservation);
	TestTrue(TEXT("Negative reservations are disabled"),
		EvaluatePriorityClientQueueAdmission(7, 700, 100, 8, 800, 101, false, -1, -1) ==
			EClientQueueAdmission::Accepted);
	TestTrue(TEXT("Disabled aggregate caps also disable their reservations"),
		EvaluatePriorityClientQueueAdmission(MAX_int32, MAX_int32, 10, 0, 0, 100, false, MAX_int32, MAX_int64) ==
			EClientQueueAdmission::Accepted);
	TestTrue(TEXT("Signed aggregate-byte overflow takes precedence over a reservation"),
		EvaluatePriorityClientQueueAdmission(0, MAX_int64 - 5, 10, 0, 0, 100, false, 0, MAX_int64) ==
			EClientQueueAdmission::ByteLimit);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterQueue_PriorityBudgetReservation,
	"RepMultiThreads.WireCompat.RouterQueue.PriorityBudgetReservation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterQueue_PriorityBudgetReservation::RunTest(const FString&)
{
	using namespace TsRepRouterQueuePolicy;
	TestEqual(TEXT("High priority can use the whole budget when low priority is empty"),
		CalculateHighPriorityByteBudget(500, 100, false, 100), static_cast<SIZE_T>(500));
	TestEqual(TEXT("Low-priority backlog receives its configured reservation"),
		CalculateHighPriorityByteBudget(500, 100, true, 100), static_cast<SIZE_T>(400));
	TestEqual(TEXT("An over-reservation preserves one high-priority datagram budget"),
		CalculateHighPriorityByteBudget(50, 100, true, 20), static_cast<SIZE_T>(20));
	TestEqual(TEXT("No high backlog leaves an over-reservation wholly available to low priority"),
		CalculateHighPriorityByteBudget(50, 100, true, 0), static_cast<SIZE_T>(0));
	TestEqual(TEXT("The high-priority minimum is clamped to the total byte budget"),
		CalculateHighPriorityByteBudget(50, 100, true, 100), static_cast<SIZE_T>(50));
	TestEqual(TEXT("High priority can use every work item when low priority is empty"),
		CalculateHighPriorityWorkBudget(100, 25, false, 1), 100);
	TestEqual(TEXT("Low-priority backlog receives reserved work examinations"),
		CalculateHighPriorityWorkBudget(100, 25, true, 1), 75);
	TestEqual(TEXT("An over-reservation preserves one high-priority examination"),
		CalculateHighPriorityWorkBudget(10, 25, true, 1), 1);
	TestEqual(TEXT("No high backlog leaves an over-reservation wholly available to low priority"),
		CalculateHighPriorityWorkBudget(10, 25, true, 0), 0);
	TestEqual(TEXT("The high-priority minimum is clamped to the total work budget"),
		CalculateHighPriorityWorkBudget(10, 25, true, 20), 10);
	TestEqual(TEXT("A negative work reservation is treated as disabled"),
		CalculateHighPriorityWorkBudget(10, -1, true, 1), 10);
	TestTrue(TEXT("A fragmented high-priority slice reports the reservation limit"),
		EvaluateClientByteBudget(600, 500, 1023, 5000) == EClientByteBudgetDecision::PassLimit);
	TestTrue(TEXT("Global exhaustion takes precedence when pass and global limits coincide"),
		EvaluateClientByteBudget(600, 500, 1023, 500) == EClientByteBudgetDecision::GlobalLimit);
	TestTrue(TEXT("A message that exactly fills the remaining pass slice is allowed"),
		EvaluateClientByteBudget(523, 500, 1023, 5000) == EClientByteBudgetDecision::Allowed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterQueue_ClientEndpointValidation,
	"RepMultiThreads.WireCompat.RouterQueue.ClientEndpointValidation",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterQueue_ClientEndpointValidation::RunTest(const FString&)
{
	using namespace TsRepRouterQueuePolicy;
	TestTrue(TEXT("A normal unicast client endpoint is accepted"),
		IsValidClientEndpoint(FIPv4Address(192, 168, 1, 20), 7777));
	TestTrue(TEXT("A loopback client endpoint remains valid for local testing"),
		IsValidClientEndpoint(FIPv4Address::InternalLoopback, 7777));
	TestFalse(TEXT("Port zero is not a routable client destination"),
		IsValidClientEndpoint(FIPv4Address(192, 168, 1, 20), 0));
	TestFalse(TEXT("The unspecified address is not a client destination"),
		IsValidClientEndpoint(FIPv4Address::Any, 7777));
	TestFalse(TEXT("The LAN broadcast address is not a client destination"),
		IsValidClientEndpoint(FIPv4Address::LanBroadcast, 7777));
	TestFalse(TEXT("Multicast addresses are not client destinations"),
		IsValidClientEndpoint(FIPv4Address(239, 1, 2, 3), 7777));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterQueue_ClientBudgetTickGeneration,
	"RepMultiThreads.WireCompat.RouterQueue.ClientBudgetTickGeneration",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterQueue_ClientBudgetTickGeneration::RunTest(const FString&)
{
	FClientBandwidthTracker Tracker;
	Tracker.RecordSent(100);
	Tracker.ResetForTick(7);
	TestEqual(TEXT("The first observed router tick resets prior accounting"),
		Tracker.BytesSentThisTick, static_cast<SIZE_T>(0));

	Tracker.RecordSent(50);
	Tracker.ResetForTick(7);
	TestEqual(TEXT("A second priority pass in the same tick shares accounting"),
		Tracker.BytesSentThisTick, static_cast<SIZE_T>(50));

	Tracker.ResetForTick(8);
	TestEqual(TEXT("The next router tick resets accounting regardless of elapsed wall time"),
		Tracker.BytesSentThisTick, static_cast<SIZE_T>(0));
	return true;
}

static_assert(std::is_same_v<decltype(&FTsRepRouter::StopAndJoin), void(*)()>,
	"Router shutdown phase 1 must remain an explicit static lifecycle operation");
static_assert(std::is_same_v<decltype(&FTsRepRouter::FinalizeShutdown), void(*)()>,
	"Router shutdown phase 2 must remain an explicit static lifecycle operation");
static_assert(std::is_same_v<decltype(&FTsRepThreadPair::RequestStop), void(FTsRepThreadPair::*)()>,
	"Replication worker shutdown must expose a signal-only phase");
static_assert(std::is_same_v<decltype(&FTsRepThreadPair::Join), void(FTsRepThreadPair::*)()>,
	"Replication worker shutdown must expose a separate join phase");
static_assert(std::is_same_v<decltype(&FTsRep::Stop), void(*)()>,
	"Replication shutdown must remain an unconditional static lifecycle operation");

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterQueue_PartialWorkerLifecycle,
	"RepMultiThreads.WireCompat.RouterQueue.PartialWorkerLifecycle",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterQueue_PartialWorkerLifecycle::RunTest(const FString&)
{
	FTsRepThreadPair Pair;
	TestFalse(TEXT("A runnable without an OS thread is not a valid initialized worker"), Pair.IsValid());

	Pair.RequestStop();
	Pair.RequestStop();
	Pair.Join();
	Pair.Join();
	TestFalse(TEXT("Repeated signal and join calls preserve the partial worker state"), Pair.IsValid());

	Pair.Stop();
	Pair.Stop();
	TestFalse(TEXT("Repeated full stops are safe after partial initialization"), Pair.IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterQueue_UniversalAdmissionLimits,
	"RepMultiThreads.WireCompat.RouterQueue.UniversalAdmissionLimits",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterQueue_UniversalAdmissionLimits::RunTest(const FString&)
{
	using namespace TsRepRouterQueuePolicy;
	TestTrue(TEXT("Exact universal message and byte limits are accepted"),
		EvaluateUniversalQueueAdmission(7, 700, 100, 8, 800, 100) ==
			EUniversalQueueAdmission::Accepted);
	TestTrue(TEXT("The next message above the count limit is rejected"),
		EvaluateUniversalQueueAdmission(8, 0, 1, 8, 800, 100) ==
			EUniversalQueueAdmission::MessageLimit);
	TestTrue(TEXT("One byte above the aggregate byte limit is rejected"),
		EvaluateUniversalQueueAdmission(0, 701, 100, 8, 800, 100) ==
			EUniversalQueueAdmission::ByteLimit);
	TestTrue(TEXT("One byte above the single-payload limit is oversized"),
		EvaluateUniversalQueueAdmission(0, 0, 101, 8, 800, 100) ==
			EUniversalQueueAdmission::Oversized);
	TestTrue(TEXT("Signed payload accounting overflow is rejected"),
		EvaluateUniversalQueueAdmission(0, MAX_int64 - 5, 10, 8, 0, 100) ==
			EUniversalQueueAdmission::ByteLimit);
	TestTrue(TEXT("Non-positive aggregate limits disable those caps"),
		EvaluateUniversalQueueAdmission(MAX_int32, MAX_int32, 100, 0, 0, 100) ==
			EUniversalQueueAdmission::Accepted);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterQueue_UniversalRetryOrdering,
	"RepMultiThreads.WireCompat.RouterQueue.UniversalRetryOrdering",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterQueue_UniversalRetryOrdering::RunTest(const FString&)
{
	TArray<int32> Deferred{ 3, 4 };
	const TArray<int32> FailedBatch{ 1, 2 };
	TsRepRouterQueuePolicy::PrependRetryBatch(Deferred, FailedBatch);
	TestEqual(TEXT("Failed records remain ahead of newer deferred work"), Deferred.Num(), 4);
	TestEqual(TEXT("First failed record remains first"), Deferred[0], 1);
	TestEqual(TEXT("Failed batch order is preserved"), Deferred[1], 2);
	TestEqual(TEXT("Existing deferred work follows the failed batch"), Deferred[2], 3);
	TestEqual(TEXT("Existing deferred tail remains last"), Deferred[3], 4);

	const TArray<int32> EmptyBatch;
	TsRepRouterQueuePolicy::PrependRetryBatch(Deferred, EmptyBatch);
	TestEqual(TEXT("An empty retry batch is a no-op"), Deferred.Num(), 4);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterQueue_DatagramSendOutcome,
	"RepMultiThreads.WireCompat.RouterQueue.DatagramSendOutcome",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterQueue_DatagramSendOutcome::RunTest(const FString&)
{
	using namespace TsRepRouterQueuePolicy;
	TestTrue(TEXT("A successful exact-byte UDP send is complete"),
		ClassifyDatagramSendOutcome(true, 1200, 1200) == EDatagramSendOutcome::Complete);
	TestTrue(TEXT("A successful short UDP send is partial"),
		ClassifyDatagramSendOutcome(true, 1199, 1200) == EDatagramSendOutcome::Partial);
	TestTrue(TEXT("A successful over-reported UDP send is also partial"),
		ClassifyDatagramSendOutcome(true, 1201, 1200) == EDatagramSendOutcome::Partial);
	TestTrue(TEXT("A negative byte result cannot be complete"),
		ClassifyDatagramSendOutcome(true, -1, 1200) == EDatagramSendOutcome::Partial);
	TestTrue(TEXT("Socket failure wins even if BytesSent happens to match"),
		ClassifyDatagramSendOutcome(false, 1200, 1200) == EDatagramSendOutcome::Failed);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterQueue_UniversalPayloadOwnership,
	"RepMultiThreads.WireCompat.RouterQueue.UniversalPayloadOwnership",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterQueue_UniversalPayloadOwnership::RunTest(const FString&)
{
	using FExpectedPushSignature = bool (FTsRepRouterRunnable::*)(TUniquePtr<FServerSideUniversalData>);
	static_assert(std::is_same_v<decltype(&FTsRepRouterRunnable::PushUniversalDataToLord), FExpectedPushSignature>,
		"The universal router handoff must consume unique ownership.");
	using FExpectedBatchPushSignature = int32 (FTsRepRouterRunnable::*)(
		TUniquePtr<FServerSideUniversalData>*, int32);
	static_assert(std::is_same_v<
		decltype(&FTsRepRouterRunnable::PushUniversalDataBatchToLord),
		FExpectedBatchPushSignature>,
		"The batched router handoff must consume a contiguous ownership array.");

	uint8 SourceBytes[] = { 1, 2, 3, 4 };
	// This test concerns generic universal-payload ownership. Client messages require a
	// complete typed route before admission, so arbitrary four-byte fixtures use object data.
	FNetworkGUID ObjectNetGUID;
	ObjectNetGUID.ObjectId = 3001;
	FServerSideUniversalData OwnedPayload(
		RouterTransfer_ObjData,
		1001,
		ObjectNetGUID,
		SourceBytes,
		UE_ARRAY_COUNT(SourceBytes));
	TestEqual(TEXT("The owned payload keeps its byte count"),
		OwnedPayload.DataSize, static_cast<SIZE_T>(UE_ARRAY_COUNT(SourceBytes)));
	TestNotNull(TEXT("A non-empty owned payload allocates storage"), OwnedPayload.Data);
	TestTrue(TEXT("The owned payload copies the source bytes"),
		FMemory::Memcmp(OwnedPayload.Data, SourceBytes, UE_ARRAY_COUNT(SourceBytes)) == 0);
	SourceBytes[0] = 99;
	TestEqual(TEXT("The owned payload is independent of its source lifetime"),
		static_cast<const uint8*>(OwnedPayload.Data)[0], static_cast<uint8>(1));

	FServerSideUniversalData EmptyPayload(
		RouterTransfer_ObjData,
		1001,
		ObjectNetGUID,
		nullptr,
		0);
	TestNull(TEXT("A zero-byte owned payload does not allocate"), EmptyPayload.Data);
	TestEqual(TEXT("A zero-byte owned payload reports zero bytes"), EmptyPayload.DataSize, static_cast<SIZE_T>(0));

	FServerCacheUniversalData CachedPayload;
	CachedPayload.Init(SourceBytes, UE_ARRAY_COUNT(SourceBytes));
	TestEqual(TEXT("The legacy cache helper keeps its byte count"),
		CachedPayload.DataSize, static_cast<SIZE_T>(UE_ARRAY_COUNT(SourceBytes)));
	TestTrue(TEXT("The legacy cache helper still performs a complete copy"),
		FMemory::Memcmp(CachedPayload.Data, SourceBytes, UE_ARRAY_COUNT(SourceBytes)) == 0);
	FServerCacheUniversalData EmptyCachedPayload;
	EmptyCachedPayload.Init(nullptr, 0);
	TestNull(TEXT("A zero-byte cached payload does not allocate"), EmptyCachedPayload.Data);

	FTsRepRouterRunnable ClosedRouter;
	TUniquePtr<FServerSideUniversalData> RejectedPayload = MakeUnique<FServerSideUniversalData>(
		RouterTransfer_ObjData,
		1001,
		ObjectNetGUID,
		SourceBytes,
		UE_ARRAY_COUNT(SourceBytes));
	TestFalse(TEXT("A router that has not opened admission rejects the payload"),
		ClosedRouter.PushUniversalDataToLord(MoveTemp(RejectedPayload)));
	TestNull(TEXT("The rejected handoff still consumes caller ownership"), RejectedPayload.Get());
	TArray<TUniquePtr<FServerSideUniversalData>, TInlineAllocator<2>> ClosedBatch;
	ClosedBatch.Emplace(MakeUnique<FServerSideUniversalData>(
		RouterTransfer_ObjData, 1001, ObjectNetGUID, SourceBytes, UE_ARRAY_COUNT(SourceBytes)));
	ClosedBatch.Emplace(MakeUnique<FServerSideUniversalData>(
		RouterTransfer_ObjData, 1001, ObjectNetGUID, SourceBytes, UE_ARRAY_COUNT(SourceBytes)));
	TestEqual(TEXT("A closed router rejects every entry in one ownership batch"),
		ClosedRouter.PushUniversalDataBatchToLord(ClosedBatch.GetData(), ClosedBatch.Num()), 0);
	TestNull(TEXT("The closed batch consumes its first entry"), ClosedBatch[0].Get());
	TestNull(TEXT("The closed batch consumes its second entry"), ClosedBatch[1].Get());

	FTsRepRouterRunnable AcceptingRouter;
	AcceptingRouter.bAcceptingMessages = true;
	TUniquePtr<FServerSideUniversalData> MalformedClientPayload = MakeUnique<FServerSideUniversalData>(
		RouterTransfer_ClientMessage, 1001, FNetworkGUID(), SourceBytes, UE_ARRAY_COUNT(SourceBytes));
	TestFalse(TEXT("Client payload without typed route is rejected before ownership admission"),
		AcceptingRouter.PushUniversalDataToLord(MoveTemp(MalformedClientPayload)));
	TestNull(TEXT("Malformed client handoff still consumes caller ownership"), MalformedClientPayload.Get());
	TArray<TUniquePtr<FServerSideUniversalData>, TInlineAllocator<2>> AcceptedBatch;
	AcceptedBatch.Emplace(MakeUnique<FServerSideUniversalData>(
		RouterTransfer_ObjData, 1001, ObjectNetGUID, SourceBytes, UE_ARRAY_COUNT(SourceBytes)));
	AcceptedBatch.Emplace(MakeUnique<FServerSideUniversalData>(
		RouterTransfer_ObjData, 1001, ObjectNetGUID, SourceBytes, UE_ARRAY_COUNT(SourceBytes)));
	FServerSideUniversalData* const ExpectedBatchFirst = AcceptedBatch[0].Get();
	FServerSideUniversalData* const ExpectedBatchSecond = AcceptedBatch[1].Get();
	TestEqual(TEXT("An open router accepts every admissible entry in one ownership batch"),
		AcceptingRouter.PushUniversalDataBatchToLord(AcceptedBatch.GetData(), AcceptedBatch.Num()), 2);
	TestNull(TEXT("The accepted batch consumes its first entry"), AcceptedBatch[0].Get());
	TestNull(TEXT("The accepted batch consumes its second entry"), AcceptedBatch[1].Get());
	int32 QueueCount = 0;
	int64 QueuePayloadBytes = 0;
	AcceptingRouter.GetUniversalTransferQueueState(QueueCount, QueuePayloadBytes);
	TestEqual(TEXT("The ownership batch accounts every queued entry"), QueueCount, 2);
	TestEqual(TEXT("The ownership batch accounts every payload byte"), QueuePayloadBytes,
		static_cast<int64>(2 * UE_ARRAY_COUNT(SourceBytes)));
	FServerSideUniversalData* BatchDequeued[2] = {
		AcceptingRouter.TakeNextUniversalTransfer(),
		AcceptingRouter.TakeNextUniversalTransfer()
	};
	TestEqual(TEXT("The batch preserves FIFO order for its first entry"),
		BatchDequeued[0], ExpectedBatchFirst);
	TestEqual(TEXT("The batch preserves FIFO order for its second entry"),
		BatchDequeued[1], ExpectedBatchSecond);
	AcceptingRouter.ReleaseUniversalTransfers(BatchDequeued, UE_ARRAY_COUNT(BatchDequeued));

	TUniquePtr<FServerSideUniversalData> AcceptedPayload = MakeUnique<FServerSideUniversalData>(
		RouterTransfer_ObjData,
		1001,
		ObjectNetGUID,
		SourceBytes,
		UE_ARRAY_COUNT(SourceBytes));
	FServerSideUniversalData* const ExpectedQueuedPayload = AcceptedPayload.Get();
	TestTrue(TEXT("An open router accepts unique payload ownership"),
		AcceptingRouter.PushUniversalDataToLord(MoveTemp(AcceptedPayload)));
	TestNull(TEXT("An accepted handoff clears caller ownership"), AcceptedPayload.Get());
	AcceptingRouter.GetUniversalTransferQueueState(QueueCount, QueuePayloadBytes);
	TestEqual(TEXT("The accepted payload increments queue count"), QueueCount, 1);
	TestEqual(TEXT("The accepted payload is accounted once"), QueuePayloadBytes,
		static_cast<int64>(UE_ARRAY_COUNT(SourceBytes)));
	FServerSideUniversalData* DequeuedPayload = AcceptingRouter.TakeNextUniversalTransfer();
	TestEqual(TEXT("The queue retains the original allocation rather than a clone"),
		DequeuedPayload, ExpectedQueuedPayload);
	AcceptingRouter.ReleaseUniversalTransfers(&DequeuedPayload, 1);
	AcceptingRouter.GetUniversalTransferQueueState(QueueCount, QueuePayloadBytes);
	TestEqual(TEXT("Releasing the payload clears queue count"), QueueCount, 0);
	TestEqual(TEXT("Releasing the payload clears byte accounting"), QueuePayloadBytes, static_cast<int64>(0));

	TUniquePtr<FServerSideUniversalData> ShutdownPayload = MakeUnique<FServerSideUniversalData>(
		RouterTransfer_ObjData,
		1001,
		ObjectNetGUID,
		SourceBytes,
		UE_ARRAY_COUNT(SourceBytes));
	TestTrue(TEXT("A second payload is admitted for shutdown-drain coverage"),
		AcceptingRouter.PushUniversalDataToLord(MoveTemp(ShutdownPayload)));
	AcceptingRouter.DoStop();
	AcceptingRouter.GetUniversalTransferQueueState(QueueCount, QueuePayloadBytes);
	TestEqual(TEXT("Shutdown drain clears queue count"), QueueCount, 0);
	TestEqual(TEXT("Shutdown drain clears byte accounting"), QueuePayloadBytes, static_cast<int64>(0));
	TestNull(TEXT("Shutdown drain leaves no queued payload"),
		AcceptingRouter.TakeNextUniversalTransfer());
	return true;
}

// THE REPORTED BUG plus the worse one found beside it. Type 79 was an internet port scanner; before
// the fix it hit EnsureAlwaysMsgf (~1.8s stack walk on the router thread, which relays every
// client's traffic, making this a cheap remote DoS. RouterMsg_UniversalTravelFailedAlert is Lord->Slave only,
// so a Lord receiving it is junk by definition, yet it hit a bare check(0): one spoofable UDP byte
// could kill a non-Shipping DS. Both must now classify as Drop.
IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_RouterDispatch_UnsolicitedIsDropped,
	"RepMultiThreads.WireCompat.RouterDispatch.UnsolicitedIsDropped",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_RouterDispatch_UnsolicitedIsDropped::RunTest(const FString&)
{
	// Lord->Slave kinds arriving at the Lord.
	TestTrue(TEXT("SlaveDeadAlert at the Lord is dropped"),
		Classify(RouterMsg_SlaveDeadAlert) == TsRepWireCompat::ERouterDispatch::Drop);
	TestTrue(TEXT("UniversalTravelFailedAlert at the Lord is dropped (was check(0))"),
		Classify(RouterMsg_UniversalTravelFailedAlert) == TsRepWireCompat::ERouterDispatch::Drop);

	// The exact byte from the 2026-07-26 log.
	TestTrue(TEXT("Observed scanner type 79 is dropped"),
		Classify(static_cast<ERouterMsgType>(79)) == TsRepWireCompat::ERouterDispatch::Drop);

	// Exhaustive sweep of the whole byte space: nothing outside the five legitimate kinds may
	// reach a handler, and no input value may assert.
	int32 NumRoutable = 0;
	for (int32 Byte = 0; Byte <= 0xFF; ++Byte)
	{
		if (Classify(static_cast<ERouterMsgType>(Byte)) != TsRepWireCompat::ERouterDispatch::Drop)
		{
			++NumRoutable;
		}
	}
	TestEqual(TEXT("Exactly five byte values are routable; all 251 others drop"), NumRoutable, 5);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepPacketIdMirrorPolicy_LifecycleOrdering,
	"RepMultiThreads.PacketIdMirror.LifecycleOrdering",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepPacketIdMirrorPolicy_LifecycleOrdering::RunTest(const FString&)
{
	constexpr PLAYER_UNIQUE_TYPE PlayerId = 0x12345678ull;
	constexpr uint64 Epoch = 7;
	constexpr uint64 GenerationA = 10;
	constexpr uint64 GenerationB = 11;
	constexpr uint64 PrimaryToken = 20;

	auto MakeUpdate = [=](const uint16 PacketId, const uint64 Generation, const uint64 Serial)
	{
		FTsRepPacketIdMirrorUpdate Update;
		Update.PlayerUniqueId = PlayerId;
		Update.PacketId = PacketId;
		Update.EndpointGeneration = Generation;
		Update.PrimarySessionToken = PrimaryToken;
		Update.Serial = Serial;
		Update.Epoch = Epoch;
		return Update;
	};

	TestTrue(TEXT("A fresh normal-player id is eligible for the mirror"),
		FTsRepPacketIdMirror::ShouldPublishFreshPacketId(PlayerId, 1, false));
	TestFalse(TEXT("A resend never advances or publishes the diagnostic mirror"),
		FTsRepPacketIdMirror::ShouldPublishFreshPacketId(PlayerId, 1, true));
	TestFalse(TEXT("An unreliable/zero id is not published"),
		FTsRepPacketIdMirror::ShouldPublishFreshPacketId(PlayerId, 0, false));
	TestFalse(TEXT("The synthetic replay client is excluded from the game-thread mirror"),
		FTsRepPacketIdMirror::ShouldPublishFreshPacketId(
			REPLAY_CLIENT_UNIQUE_ID, 1, false));

	const FTsRepPacketIdMirrorUpdate BeforeWrap =
		MakeUpdate(static_cast<uint16>(65534), GenerationA, 100);
	const FTsRepPacketIdMirrorUpdate AfterWrap =
		MakeUpdate(static_cast<uint16>(1), GenerationA, 101);
	TestTrue(TEXT("Serial order accepts 65534-to-1 packet-id wrap instead of taking numeric max"),
		FTsRepPacketIdMirror::ClassifyUpdate(
			&BeforeWrap, AfterWrap, Epoch, true) ==
		ETsRepPacketIdMirrorDecision::Apply);

	FTsRepPacketIdMirrorUpdate Reset = MakeUpdate(0, GenerationA, 102);
	TestTrue(TEXT("A newer same-route reset installs a zero tombstone"),
		FTsRepPacketIdMirror::ClassifyReset(
			&AfterWrap, Reset, Epoch, true) ==
		ETsRepPacketIdMirrorDecision::Apply);
	TestTrue(TEXT("An active route retains the reset tombstone for ordering"),
		FTsRepPacketIdMirror::ShouldRetainResetTombstone(true));
	TestFalse(TEXT("A retired route removes its reset tombstone"),
		FTsRepPacketIdMirror::ShouldRetainResetTombstone(false));
	const FTsRepPacketIdMirrorUpdate NewerSameRoute =
		MakeUpdate(2, GenerationA, 103);
	TestTrue(TEXT("An older reset cannot replace a newer mirror while the route remains active"),
		FTsRepPacketIdMirror::ClassifyReset(
			&NewerSameRoute, Reset, Epoch, true) ==
		ETsRepPacketIdMirrorDecision::SerialStale);
	TestTrue(TEXT("A retired exact route may erase a newer mirror without retaining a leak"),
		FTsRepPacketIdMirror::ClassifyReset(
			&NewerSameRoute, Reset, Epoch, false) ==
		ETsRepPacketIdMirrorDecision::Apply);
	TestTrue(TEXT("An older batch delivered after reset cannot resurrect its packet id"),
		FTsRepPacketIdMirror::ClassifyUpdate(
			&Reset, AfterWrap, Epoch, true) ==
		ETsRepPacketIdMirrorDecision::SerialStale);

	const FTsRepPacketIdMirrorUpdate NewRoute = MakeUpdate(2, GenerationB, 103);
	FTsRepPacketIdMirrorUpdate DelayedOldRouteReset = MakeUpdate(0, GenerationA, 104);
	TestTrue(TEXT("A delayed old-route reset cannot erase a replacement route"),
		FTsRepPacketIdMirror::ClassifyReset(
			&NewRoute, DelayedOldRouteReset, Epoch, false) ==
		ETsRepPacketIdMirrorDecision::RouteStale);
	TestFalse(TEXT("A same-primary generation change makes the old-route mirror unreadable"),
		FTsRepPacketIdMirror::IsReadable(AfterWrap, Epoch, false));
	TestTrue(TEXT("The active replacement route remains readable"),
		FTsRepPacketIdMirror::IsReadable(NewRoute, Epoch, true));
	TestTrue(TEXT("Shutdown epoch invalidation rejects a queued pre-stop batch"),
		FTsRepPacketIdMirror::ClassifyUpdate(
			nullptr, NewRoute, Epoch + 1, true) ==
		ETsRepPacketIdMirrorDecision::EpochStale);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_PlayerIdentityRejectsUntrustedEndpoints,
	"RepMultiThreads.WireCompat.PlayerIdentityRejectsUntrustedEndpoints",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_PlayerIdentityRejectsUntrustedEndpoints::RunTest(const FString&)
{
	PLAYER_UNIQUE_TYPE PlayerId = 0;
	TestTrue(TEXT("A valid IPv4 endpoint packs"),
		TsRepWireCompat::LegacyIPv4Endpoint::TryPackEndpoint(TEXT("192.168.1.20"), 7777, PlayerId));
	TestNotEqual(TEXT("A valid endpoint never maps to the invalid zero identity"), PlayerId, static_cast<PLAYER_UNIQUE_TYPE>(0));
	TestEqual(TEXT("Existing IPv4 wire layout is unchanged"), PlayerId, static_cast<PLAYER_UNIQUE_TYPE>(0xC0A801141E61ull));
	PLAYER_UNIQUE_TYPE RemappedId = 0;
	TsRepWireCompat::LegacyIPv4Endpoint::TryPackEndpoint(FIPv4Address(0xC0A80114u), 8888, RemappedId);
	TestEqual(TEXT("Cached address uses the current bootstrap port"), RemappedId, static_cast<PLAYER_UNIQUE_TYPE>(0xC0A8011422B8ull));

	FIPv4Address Address;
	uint16 Port = 0;
	TsRepWireCompat::LegacyIPv4Endpoint::UnpackEndpoint(PlayerId, Address, Port);
	TestEqual(TEXT("Packed IPv4 round-trips"), Address.ToString(), FString(TEXT("192.168.1.20")));
	TestEqual(TEXT("Packed port round-trips"), Port, static_cast<uint16>(7777));

	for (const FString& Invalid : {
		FString(TEXT("2001:db8::1")),
		FString(TEXT("::ffff:192.168.1.20")),
		FString(TEXT("::ffff:10.168.1.20")),
		FString(TEXT("::1")),
		FString(TEXT("[::1]")),
		FString(TEXT("game.example")),
		FString(TEXT("")),
		FString(TEXT("1..2.3")),
		FString(TEXT("1.2.3.4.")),
		FString(TEXT("1.2.3")),
		FString(TEXT("+1.2.3.4")),
		FString(TEXT(" 1.2.3.4")),
		FString(TEXT("99999999999999999999.2.3.4")),
		FString(TEXT("192.168.1.999")),
		FString(TEXT("192.168.1.20junk")) })
	{
		PlayerId = 123;
		TestFalse(*FString::Printf(TEXT("Rejects invalid endpoint [%s]"), *Invalid),
			TsRepWireCompat::LegacyIPv4Endpoint::TryPackEndpoint(Invalid, 7777, PlayerId));
		TestEqual(TEXT("Rejected endpoint clears its output identity"), PlayerId, static_cast<PLAYER_UNIQUE_TYPE>(0));
	}
	PlayerId = 123;
	TestFalse(TEXT("Zero endpoint port is rejected"), TsRepWireCompat::LegacyIPv4Endpoint::TryPackEndpoint(TEXT("192.168.1.20"), 0, PlayerId));
	TestEqual(TEXT("Invalid port clears identity"), PlayerId, static_cast<PLAYER_UNIQUE_TYPE>(0));
	return true;
}

// ---------------------------------------------------------------------------------------------
// IPv6 endpoint / opaque identity coverage (plan sections 1, 4, 5, 6, 7, 8).
// ---------------------------------------------------------------------------------------------

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEndpoint_KeyRoundTrip,
	"RepMultiThreads.Endpoint.KeyRoundTrip",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpoint_KeyRoundTrip::RunTest(const FString&)
{
	const FTsRepEndpointKey V4 = MakeEndpointKey(4, { 192, 168, 1, 20 }, 7777);
	TestTrue(TEXT("A native IPv4 key is valid"), V4.IsValid());
	TestTrue(TEXT("A native IPv4 key reports the IPv4 family"), V4.IsIPv4());
	TestFalse(TEXT("A native IPv4 key is not IPv6"), V4.IsIPv6());
	TestEqual(TEXT("An IPv4 key requests the IPv4 protocol"),
		V4.GetProtocolType(), FName(FNetworkProtocolTypes::IPv4));
	TestEqual(TEXT("An IPv4 key formats as host:port"),
		V4.ToString(), FString(TEXT("192.168.1.20:7777")));

	const FTsRepEndpointKey V6 = MakeEndpointKey(6, {
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 9527);
	TestTrue(TEXT("A native IPv6 key is valid"), V6.IsValid());
	TestTrue(TEXT("A native IPv6 key reports the IPv6 family"), V6.IsIPv6());
	TestFalse(TEXT("A native IPv6 key is not IPv4"), V6.IsIPv4());
	TestEqual(TEXT("An IPv6 key requests the IPv6 protocol"),
		V6.GetProtocolType(), FName(FNetworkProtocolTypes::IPv6));
	TestTrue(TEXT("An IPv6 key brackets its address in text form"),
		V6.ToString().StartsWith(TEXT("[2001:db8:0:0:0:0:0:1]:")));
	TestTrue(TEXT("An IPv6 key keeps its port in text form"),
		V6.ToString().EndsWith(TEXT(":9527")));

	TestTrue(TEXT("Equal keys compare equal"), V4 == MakeEndpointKey(4, { 192, 168, 1, 20 }, 7777));
	TestTrue(TEXT("A different port is a different key"),
		!(V4 == MakeEndpointKey(4, { 192, 168, 1, 20 }, 7778)));
	TestTrue(TEXT("A different family is a different key"),
		!(V4 == MakeEndpointKey(6, { 192, 168, 1, 20 }, 7777)));
	TestEqual(TEXT("Equal keys hash identically"),
		GetTypeHash(V4), GetTypeHash(MakeEndpointKey(4, { 192, 168, 1, 20 }, 7777)));
	TestNotEqual(TEXT("Scope participates in equality"),
		GetTypeHash(V6), GetTypeHash(MakeEndpointKey(6, {
			0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 9527, 7)));
	TestTrue(TEXT("Scope participates in equality (value)"),
		!(V6 == MakeEndpointKey(6, {
			0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 9527, 7)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEndpoint_RejectsUnusableAddresses,
	"RepMultiThreads.Endpoint.RejectsUnusableAddresses",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpoint_RejectsUnusableAddresses::RunTest(const FString&)
{
	TestFalse(TEXT("A zero family is invalid"), MakeEndpointKey(0, { 1, 2, 3, 4 }, 7777).IsValid());
	TestFalse(TEXT("An unsupported family is invalid"), MakeEndpointKey(5, { 1, 2, 3, 4 }, 7777).IsValid());
	TestFalse(TEXT("A zero port is invalid"), MakeEndpointKey(4, { 192, 168, 1, 20 }, 0).IsValid());
	TestFalse(TEXT("The IPv4 unspecified address is invalid"),
		MakeEndpointKey(4, { 0, 0, 0, 0 }, 7777).IsValid());
	TestFalse(TEXT("The IPv6 unspecified address is invalid"),
		MakeEndpointKey(6, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 }, 7777).IsValid());
	TestFalse(TEXT("An IPv4 multicast address is invalid"),
		MakeEndpointKey(4, { 224, 0, 0, 1 }, 7777).IsValid());
	TestFalse(TEXT("An IPv4 multicast upper-bound address is invalid"),
		MakeEndpointKey(4, { 239, 255, 255, 255 }, 7777).IsValid());
	TestFalse(TEXT("An IPv6 multicast address is invalid"),
		MakeEndpointKey(6, { 0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 7777).IsValid());
	TestTrue(TEXT("An address just outside the IPv4 multicast range is still valid"),
		MakeEndpointKey(4, { 240, 0, 0, 1 }, 7777).IsValid());
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEndpoint_LoopbackPolicy,
	"RepMultiThreads.Endpoint.LoopbackPolicy",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpoint_LoopbackPolicy::RunTest(const FString&)
{
	const FTsRepEndpointKey V4Loopback = MakeEndpointKey(4, { 127, 0, 0, 1 }, 9527);
	const FTsRepEndpointKey V4OtherLoopback = MakeEndpointKey(4, { 127, 0, 0, 2 }, 9527);
	const FTsRepEndpointKey V6Loopback = MakeEndpointKey(6, {
		0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 9527);

	TestTrue(TEXT("IPv4 loopback identifies itself"), V4Loopback.IsLoopback());
	TestTrue(TEXT("Every 127/8 address identifies as loopback"), V4OtherLoopback.IsLoopback());
	TestTrue(TEXT("IPv6 loopback identifies itself"), V6Loopback.IsLoopback());

	TestFalse(TEXT("Loopback is rejected for a public route by default"), V4Loopback.IsValid());
	TestFalse(TEXT("IPv6 loopback is rejected for a public route by default"), V6Loopback.IsValid());
	TestTrue(TEXT("Loopback is accepted when the caller opts in"), V4Loopback.IsValid(true));
	TestTrue(TEXT("IPv6 loopback is accepted when the caller opts in"), V6Loopback.IsValid(true));

	// The authenticated process-local Slave path is the one place loopback is legitimate.
	TestTrue(TEXT("The exact IPv4 loopback endpoint is an allowed Slave source"),
		TsRepWireCompat::IsAllowedSlaveSource(MakeEndpointKey(4, { 127, 0, 0, 1 }, 1234)));
	TestFalse(TEXT("Another 127/8 address is not an allowed Slave source"),
		TsRepWireCompat::IsAllowedSlaveSource(MakeEndpointKey(4, { 127, 0, 0, 2 }, 1234)));
	TestFalse(TEXT("IPv6 loopback is not an allowed Slave source"),
		TsRepWireCompat::IsAllowedSlaveSource(MakeEndpointKey(6, {
			0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 1234)));
	TestFalse(TEXT("A public IPv4 address is not an allowed Slave source"),
		TsRepWireCompat::IsAllowedSlaveSource(MakeEndpointKey(4, { 8, 8, 8, 8 }, 1234)));
	TestFalse(TEXT("A public IPv6 address is not an allowed Slave source"),
		TsRepWireCompat::IsAllowedSlaveSource(MakeEndpointKey(6, {
			0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 1234)));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEndpoint_MappedIPv6IsCanonicalizedOnce,
	"RepMultiThreads.Endpoint.MappedIPv6IsCanonicalizedOnce",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpoint_MappedIPv6IsCanonicalizedOnce::RunTest(const FString&)
{
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!Subsystem)
	{
		AddWarning(TEXT("No socket subsystem; the mapped-address policy cannot be exercised here."));
		return true;
	}

	// ::ffff:192.168.1.20 must never create a second identity for the same IPv4 client.
	TSharedPtr<FInternetAddr> Mapped = MakeInternetAddr(TEXT("::ffff:192.168.1.20"), 7777);
	if (!Mapped.IsValid())
	{
		AddWarning(TEXT("The platform did not parse the IPv4-mapped literal; policy not exercised."));
		return true;
	}
	FTsRepEndpointKey MappedKey;
	TestTrue(TEXT("An IPv4-mapped address is accepted"),
		FTsRepEndpointKey::FromInternetAddr(*Mapped, MappedKey));
	TestTrue(TEXT("The mapped address is normalized to the IPv4 family"), MappedKey.IsIPv4());
	TestEqual(TEXT("The mapped address keeps the four IPv4 bytes"), MappedKey.Address[0], static_cast<uint8>(192));
	TestEqual(TEXT("The mapped address keeps the four IPv4 bytes (2)"), MappedKey.Address[3], static_cast<uint8>(20));
	TestEqual(TEXT("The mapped address keeps its port"), MappedKey.Port, static_cast<uint16>(7777));

	// Canonicalization is idempotent: a second pass through an IPv4 address yields the same key.
	TSharedPtr<FInternetAddr> Native = MakeInternetAddr(TEXT("192.168.1.20"), 7777);
	TestTrue(TEXT("The native IPv4 form is accepted"), Native.IsValid());
	FTsRepEndpointKey NativeKey;
	TestTrue(TEXT("The native IPv4 form converts"), FTsRepEndpointKey::FromInternetAddr(*Native, NativeKey));
	TestTrue(TEXT("The mapped and native forms produce one identity"), MappedKey == NativeKey);
	TestEqual(TEXT("The mapped and native forms hash identically"),
		GetTypeHash(MappedKey), GetTypeHash(NativeKey));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEndpoint_ParseAndToInternetAddr,
	"RepMultiThreads.Endpoint.ParseAndToInternetAddr",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpoint_ParseAndToInternetAddr::RunTest(const FString&)
{
	ISocketSubsystem* Subsystem = ISocketSubsystem::Get(PLATFORM_SOCKETSUBSYSTEM);
	if (!Subsystem)
	{
		AddWarning(TEXT("No socket subsystem; parse/convert round trip cannot be exercised here."));
		return true;
	}

	// A colon in the literal must select the IPv6 family, not silently fail as IPv4.
	FTsRepEndpointKey Parsed6;
	TestTrue(TEXT("An IPv6 literal parses"),
		FTsRepEndpointKey::Parse(TEXT("2001:db8::1"), 9527, Parsed6));
	TestTrue(TEXT("The parsed IPv6 literal keeps its family"), Parsed6.IsIPv6());
	TestEqual(TEXT("The parsed IPv6 literal keeps its port"), Parsed6.Port, static_cast<uint16>(9527));
	TestEqual(TEXT("The parsed IPv6 literal keeps its bytes"),
		Parsed6.Address[0], static_cast<uint8>(0x20));

	FTsRepEndpointKey Parsed4;
	TestTrue(TEXT("An IPv4 literal parses"), FTsRepEndpointKey::Parse(TEXT("192.168.1.20"), 7777, Parsed4));
	TestTrue(TEXT("The parsed IPv4 literal keeps its family"), Parsed4.IsIPv4());

	// A failing Parse clears its output, so the negative cases use their own key: otherwise the
	// successful key above would be wiped before the conversion round trip.
	FTsRepEndpointKey Rejected;
	TestFalse(TEXT("A zero port is rejected by Parse"),
		FTsRepEndpointKey::Parse(TEXT("192.168.1.20"), 0, Rejected));
	TestFalse(TEXT("A hostname is not accepted as a literal endpoint"),
		FTsRepEndpointKey::Parse(TEXT("game.example"), 7777, Rejected));
	TestFalse(TEXT("An empty literal is rejected"),
		FTsRepEndpointKey::Parse(FString(), 7777, Rejected));
	TestFalse(TEXT("A malformed IPv4 literal is rejected"),
		FTsRepEndpointKey::Parse(TEXT("192.168.1.999"), 7777, Rejected));

	// ToInternetAddr must build an address in the key's own family: deriving the family from a
	// default-constructed address is what silently kept the client IPv4-only.
	FTsRepEndpointKey RoundTrip6;
	TestTrue(TEXT("An IPv6 literal parses for the round trip"),
		FTsRepEndpointKey::Parse(TEXT("2001:db8::1"), 9527, RoundTrip6));
	TSharedPtr<FInternetAddr> Addr6 = RoundTrip6.ToInternetAddr(Subsystem);
	TestTrue(TEXT("ToInternetAddr builds an IPv6 address"), Addr6.IsValid());
	if (Addr6.IsValid())
	{
		TestEqual(TEXT("The built address uses the IPv6 protocol"),
			Addr6->GetProtocolType(), FName(FNetworkProtocolTypes::IPv6));
		TestEqual(TEXT("The built address keeps the port"), Addr6->GetPort(), 9527);
		TestEqual(TEXT("The built address keeps all sixteen bytes"), Addr6->GetRawIp().Num(), 16);
		FTsRepEndpointKey BackKey;
		TestTrue(TEXT("The built address converts back"),
			FTsRepEndpointKey::FromInternetAddr(*Addr6, BackKey));
		TestTrue(TEXT("The IPv6 round trip is lossless"), BackKey == RoundTrip6);
	}

	TSharedPtr<FInternetAddr> Addr4 = Parsed4.ToInternetAddr(Subsystem);
	TestTrue(TEXT("ToInternetAddr builds an IPv4 address"), Addr4.IsValid());
	if (Addr4.IsValid())
	{
		TestEqual(TEXT("The built address uses the IPv4 protocol"),
			Addr4->GetProtocolType(), FName(FNetworkProtocolTypes::IPv4));
		TestEqual(TEXT("The built address keeps four bytes"), Addr4->GetRawIp().Num(), 4);
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepRouter_EnvelopeRoundTrip,
	"RepMultiThreads.Router.EnvelopeRoundTrip",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepRouter_EnvelopeRoundTrip::RunTest(const FString&)
{
	const FGuid DSInstance(1, 2, 3, 4);
	const FGuid LordInstance(5, 6, 7, 8);
	// The Lord/Slave envelope must carry both families. The previous framing was an IPv4
	// address packed with a port, so an IPv6 public endpoint could not survive the router.
	const FTsRepEndpointKey V4 = MakeEndpointKey(4, { 203, 0, 113, 9 }, 60001);
	const FTsRepEndpointKey V6 = MakeEndpointKey(6, {
		0x20, 0x01, 0x0d, 0xb8, 0xaa, 0xbb, 0xcc, 0xdd, 0, 0, 0, 0, 0, 0, 0, 2 }, 60002, 11);

	for (const FTsRepEndpointKey& Source : { V4, V6 })
	{
		FTsRepWriter_RouterData Writer(Source, DSInstance, LordInstance);
		// The wire envelope is [endpoint snapshot][router message kind]; ExtractData consumes
		// both, so the kind must be appended for the decode to be complete.
		Writer << RouterMsg_ClientMessage;
		const TArray<uint8> Buffer = CopyWriterBuffer(Writer);
		FTsRepReader_RouterData Reader(Buffer.GetData(), Buffer.Num());
		FTsRepEndpointKey Decoded;
		ERouterMsgType DecodedType = RouterMsg_SlaveHeartbeat;
		TestTrue(TEXT("Envelope is accepted"), Reader.ExtractData(Decoded, DecodedType));
		TestEqual(TEXT("DS instance is preserved"), Reader.Instance, DSInstance);
		TestEqual(TEXT("Lord instance is preserved"), Reader.LordInstance, LordInstance);
		const FString Prefix = FString::Printf(TEXT("family %u"), Source.Family);
		TestFalse(*(Prefix + TEXT(" decodes without a read error")), Reader.HasReadError());
		TestTrue(*(Prefix + TEXT(" survives the envelope byte for byte")), Decoded == Source);
		TestEqual(*(Prefix + TEXT(" preserves the port")), Decoded.Port, Source.Port);
		TestEqual(*(Prefix + TEXT(" preserves the scope")), Decoded.ScopeId, Source.ScopeId);
		TestEqual(*(Prefix + TEXT(" preserves the message kind")),
			static_cast<int32>(DecodedType), static_cast<int32>(RouterMsg_ClientMessage));
	}

	// The empty-endpoint form used for router-generated messages stays decodable.
	FTsRepWriter_RouterData ControlWriter(RouterMsg_SlaveHeartbeat, DSInstance, LordInstance);
	const TArray<uint8> ControlBuffer = CopyWriterBuffer(ControlWriter);
	FTsRepReader_RouterData ControlReader(ControlBuffer.GetData(), ControlBuffer.Num());
	FTsRepEndpointKey ControlEndpoint;
	ERouterMsgType ControlType = RouterMsg_ClientMessage;
	TestTrue(TEXT("Control envelope is accepted"), ControlReader.ExtractData(ControlEndpoint, ControlType));
	TestFalse(TEXT("The control envelope decodes without a read error"), ControlReader.HasReadError());
	TestEqual(TEXT("The control envelope carries its message kind"),
		static_cast<int32>(ControlType), static_cast<int32>(RouterMsg_SlaveHeartbeat));

	// A truncated envelope must fail rather than decode a plausible endpoint.
	FTsRepWriter_RouterData FullWriter(V6, DSInstance, LordInstance);
	FullWriter << RouterMsg_ClientMessage;
	const TArray<uint8> Full = CopyWriterBuffer(FullWriter);
	for (int32 Length = 0; Length < Full.Num(); ++Length)
	{
		FTsRepReader_RouterData Truncated(Full.GetData(), Length);
		FTsRepEndpointKey Endpoint;
		ERouterMsgType Type = RouterMsg_ClientMessage;
		TestFalse(TEXT("Truncated envelope is rejected"), Truncated.ExtractData(Endpoint, Type));
		TestTrue(*FString::Printf(TEXT("A %d-byte envelope reports a read error"), Length),
			Truncated.HasReadError());
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_OpaquePlayerIdIsRequired,
	"RepMultiThreads.WireCompat.OpaquePlayerIdIsRequired",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_OpaquePlayerIdIsRequired::RunTest(const FString&)
{
	TsRepWireCompat::FValidatedClientDatagram Validated;
	const uint64 PlayerId = 0xA1B2C3D4E5F60718ull;

	// A heartbeat that carries a player id is accepted and exposes it.
	const TArray<uint8> Heartbeat = BuildClientDatagram(
		RouterMsg_ClientHeartbeat, true, Msg_HandShake, false,
		ETsRPCReliability::Unreliable, 1001, 7777, 456,
		TsRepWireCompat::TsRepProtocolVersion, TsRepWireCompat::TsRepRequiredFeatureBitsV3,
		0x123456789ABCDEF0ull, PlayerId);
	TestTrue(TEXT("A heartbeat with an opaque player id is accepted"),
		TsRepWireCompat::ValidateClientDatagram(Heartbeat.GetData(), Heartbeat.Num(), true, Validated));
	TestEqual(TEXT("The heartbeat exposes the opaque player id"), Validated.PlayerId, PlayerId);

	// The same frame with a zero identity is a v2-shaped frame and must fail closed: identity
	// must never be inferred from the source endpoint.
	const TArray<uint8> AnonymousHeartbeat = BuildClientDatagram(
		RouterMsg_ClientHeartbeat, true, Msg_HandShake, false,
		ETsRPCReliability::Unreliable, 1001, 7777, 456,
		TsRepWireCompat::TsRepProtocolVersion, TsRepWireCompat::TsRepRequiredFeatureBitsV3,
		0x123456789ABCDEF0ull, 0ull);
	TestFalse(TEXT("A heartbeat without an opaque player id is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			AnonymousHeartbeat.GetData(), AnonymousHeartbeat.Num(), true, Validated));

	// Msg_Port carries the opaque player id exactly once, in the common body.
	const TArray<uint8> Port = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_Port, false,
		ETsRPCReliability::Unreliable, 1001, 7777, 456,
		TsRepWireCompat::TsRepProtocolVersion, TsRepWireCompat::TsRepRequiredFeatureBitsV3,
		0, PlayerId);
	TestTrue(TEXT("A v3 Msg_Port with an opaque player id is accepted"),
		TsRepWireCompat::ValidateClientDatagram(Port.GetData(), Port.Num(), true, Validated));
	TestEqual(TEXT("Msg_Port exposes the opaque player id"), Validated.PlayerId, PlayerId);
	TestEqual(TEXT("Msg_Port exposes the protocol version"),
		Validated.ProtocolVersion, TsRepWireCompat::TsRepProtocolVersion);
	TestEqual(TEXT("Msg_Port exposes the v3 feature bits"),
		Validated.FeatureBits, TsRepWireCompat::TsRepRequiredFeatureBitsV3);

	const TArray<uint8> AnonymousPort = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_Port, false,
		ETsRPCReliability::Unreliable, 1001, 7777, 456,
		TsRepWireCompat::TsRepProtocolVersion, TsRepWireCompat::TsRepRequiredFeatureBitsV3,
		0, 0ull);
	TestFalse(TEXT("A Msg_Port without an opaque player id is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			AnonymousPort.GetData(), AnonymousPort.Num(), true, Validated));

	// A peer claiming v3 without the mandatory opaque-identity feature bit is rejected.
	const TArray<uint8> MissingOpaqueBit = BuildClientDatagram(
		RouterMsg_ClientMessage, true, Msg_Port, false,
		ETsRPCReliability::Unreliable, 1001, 7777, 456,
		TsRepWireCompat::TsRepProtocolVersion, TsRepWireCompat::TsRepRequiredFeatureBits,
		0, PlayerId);
	TestFalse(TEXT("A Msg_Port without the opaque-identity feature bit is rejected"),
		TsRepWireCompat::ValidateClientDatagram(
			MissingOpaqueBit.GetData(), MissingOpaqueBit.Num(), true, Validated));

	// Every exact prefix length must fail closed rather than decode a plausible frame.
	for (int32 Length = 0; Length < Port.Num(); ++Length)
	{
		TestFalse(*FString::Printf(TEXT("A %d-byte Msg_Port is rejected"), Length),
			TsRepWireCompat::ValidateClientDatagram(Port.GetData(), Length, true, Validated));
	}
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepEndpoint_AddressOnlyKey,
	"RepMultiThreads.Endpoint.AddressOnlyKey",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepEndpoint_AddressOnlyKey::RunTest(const FString&)
{
	const FTsRepEndpointKey V6 = MakeEndpointKey(6, {
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 9527, 9);
	const FTsRepEndpointKey AddressOnly = V6.GetAddressOnly();

	TestEqual(TEXT("Address-only clears the port"), AddressOnly.Port, static_cast<uint16>(0));
	TestEqual(TEXT("Address-only keeps the family"), AddressOnly.Family, static_cast<uint8>(6));
	TestEqual(TEXT("Address-only keeps the scope"), AddressOnly.ScopeId, static_cast<uint32>(9));
	TestTrue(TEXT("Address-only keeps the address bytes"),
		AddressOnly.Address[0] == V6.Address[0] && AddressOnly.Address[15] == V6.Address[15]);
	TestTrue(TEXT("Address-only is not equal to the full key"), !(AddressOnly == V6));

	// Two ports on one host collapse to one accounting key: the per-source admission limit counts
	// hosts, so a client cannot escape it by varying its source port.
	const FTsRepEndpointKey OtherPort = MakeEndpointKey(6, {
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 1234, 9);
	TestTrue(TEXT("Two ports on one host share one accounting key"),
		OtherPort.GetAddressOnly() == AddressOnly);
	TestEqual(TEXT("Two ports on one host hash to one accounting key"),
		GetTypeHash(OtherPort.GetAddressOnly()), GetTypeHash(AddressOnly));

	// A different address or a different scope must not collapse into the same bucket.
	const FTsRepEndpointKey OtherAddress = MakeEndpointKey(6, {
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 }, 9527, 9);
	TestTrue(TEXT("A different address is a different accounting key"),
		!(OtherAddress.GetAddressOnly() == AddressOnly));
	TestTrue(TEXT("A different scope is a different accounting key"),
		!(MakeEndpointKey(6, {
			0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 }, 9527, 10)
			.GetAddressOnly() == AddressOnly));

	TestEqual(TEXT("GetAddressOnly does not mutate the receiver"), V6.Port, static_cast<uint16>(9527));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepWireCompat_IPv6EndpointAdmission,
	"RepMultiThreads.WireCompat.RouterDispatch.IPv6EndpointAdmission",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepWireCompat_IPv6EndpointAdmission::RunTest(const FString&)
{
	using namespace TsRepHandshakeAdmission;
	FState State;
	// A native IPv6 client must be admissible at all: the packed-uint64 endpoint id this layer used
	// to carry could not represent one, so no IPv6 client could ever pass Msg_Port admission.
	const FTsRepEndpointKey V6Endpoint = MakeEndpointKey(6, {
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0a }, 50001);
	const FTsRepEndpointKey V6SameHostOtherPort = MakeEndpointKey(6, {
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0a }, 50002);
	const FTsRepEndpointKey V6OtherHost = MakeEndpointKey(6, {
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0b }, 50001);
	const FTsRepEndpointKey V6Source = V6Endpoint.GetAddressOnly();

	uint64 Generation = 0;
	TestTrue(TEXT("An IPv6 source endpoint is admitted"),
		State.TryAdmit(7001, V6Source, V6Endpoint, 6001, 9001, 1.0, 30.0, 8, 2, Generation) ==
			EResult::Admitted);
	TestTrue(TEXT("The IPv6 admission receives a nonzero generation"), Generation != 0);

	// Same host, different port: one host bucket.
	uint64 SecondGeneration = 0;
	TestTrue(TEXT("A second IPv6 port from the same host shares the per-source bucket"),
		State.TryAdmit(7002, V6Source, V6SameHostOtherPort, 6002, 9002, 1.1, 30.0, 8, 2,
			SecondGeneration) == EResult::Admitted);
	TestEqual(TEXT("Both IPv6 ports count against one host bucket"),
		State.NumForSource(V6Source), 2);

	// The per-source cap must still bite on IPv6.
	uint64 RejectedGeneration = 99;
	TestTrue(TEXT("The per-source cap is enforced for an IPv6 host"),
		State.TryAdmit(7004, V6Source, MakeEndpointKey(6, {
			0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0a }, 50003),
			6004, 9004, 1.2, 30.0, 8, 2, RejectedGeneration) == EResult::PerSourceLimit);
	TestEqual(TEXT("A per-source rejection clears its generation"),
		RejectedGeneration, static_cast<uint64>(0));

	// A different IPv6 address is its own bucket.
	const FTsRepEndpointKey V6OtherSource = V6OtherHost.GetAddressOnly();
	uint64 OtherGeneration = 0;
	TestTrue(TEXT("A different IPv6 host is admitted into its own bucket"),
		State.TryAdmit(7003, V6OtherSource, V6OtherHost, 6003, 9003, 1.3, 30.0, 8, 2,
			OtherGeneration) == EResult::Admitted);
	TestEqual(TEXT("The second IPv6 host has its own bucket"), State.NumForSource(V6OtherSource), 1);
	TestEqual(TEXT("The first IPv6 host bucket is unchanged"), State.NumForSource(V6Source), 2);

	// Scope is part of the identity, so the same address on another interface is another source.
	const FTsRepEndpointKey ScopedEndpoint = MakeEndpointKey(6, {
		0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x0b }, 50001, 7);
	const FTsRepEndpointKey ScopedSource = ScopedEndpoint.GetAddressOnly();
	uint64 ScopedGeneration = 0;
	TestTrue(TEXT("A scoped IPv6 address is admitted as its own source"),
		State.TryAdmit(7005, ScopedSource, ScopedEndpoint, 6005, 9005, 1.4, 30.0, 8, 2,
			ScopedGeneration) == EResult::Admitted);
	TestEqual(TEXT("The scoped address does not share the unscoped host bucket"),
		State.NumForSource(ScopedSource), 1);
	TestEqual(TEXT("The unscoped host bucket is unchanged by the scoped client"),
		State.NumForSource(V6OtherSource), 1);

	// An exact retry is still coalesced rather than consuming a second slot.
	uint64 RetryGeneration = 0;
	TestTrue(TEXT("An exact IPv6 retry is coalesced"),
		State.TryAdmit(7001, V6Source, V6Endpoint, 6001, 9001, 1.5, 30.0, 8, 2, RetryGeneration) ==
			EResult::Duplicate);
	TestEqual(TEXT("A coalesced retry consumes no extra slot"), State.NumForSource(V6Source), 2);
	return true;
}

#endif // WITH_DEV_AUTOMATION_TESTS
