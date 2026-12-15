// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "GameNetConnection.h"
#include "TsRepIdleAck.h"
#include "RmtBenchmarkCounters.h"
#include "TsRepSocket.h"
#include "TsRepClientWire.h"
#include "TsRepPlayerIdentity.h"
#include "TsRepPrimaryIPv6.h"
#include "TsRepIPv6Diagnostics.h"

#include "GameNetDriver.h"
#include "RepUtils.h"
#include "Sockets.h"
#include "TsRep.h"
#include "TsRepThread.h"
#include "TsRepWireCompat.h"
#include "TsRepRouter.h"
#include "TsRepThread.inl" // template defs for PushCommonPendingDataWith1Params (game-thread -> rep-thread push)
#include "GameFramework/PlayerController.h"
#include "Engine/ActorChannel.h"
#include "Net/Core/Connection/NetCloseResult.h"
#include "HAL/IConsoleManager.h"
#include "HAL/FileManager.h"
#include "Async/Async.h"
#include "Containers/Ticker.h"
#include "Misc/CommandLine.h"
#include "Misc/Parse.h"

// Clamp values to keep channel preallocation under control (prevents multi-megabyte allocations per connection)
namespace TsRep::NetConnection
{
static constexpr int32 MinChannelReserve = 256;
static constexpr int32 HardChannelCap = 65535; // Matches historical MaxChannelSize upper bound
static FTsRepPlayerIdentityAllocator PrimarySessionTokens;
static FTsRepPlayerIdentityAllocator OpaquePlayerIds;
#if WITH_DEV_AUTOMATION_TESTS
// This owned-process fixture deliberately exercises the exceptional same-ID
// replacement that the production allocator otherwise avoids.
static uint64 I03FirstPlayerId = 0;
static uint64 I03FirstPrimaryToken = 0;
static uint32 I03RegisteredPrimaries = 0;

static bool I03Enabled()
{
	return FParse::Param(FCommandLine::Get(), TEXT("TsRepIPv6Acceptance")) &&
		FParse::Param(FCommandLine::Get(), TEXT("TsRepAcceptanceI03SamePlayerId"));
}
#endif

static uint64 GeneratePrimarySessionToken()
{
	return PrimarySessionTokens.Allocate();
}

static uint64 AllocateOpaquePlayerId()
{
	return OpaquePlayerIds.Allocate();
}
static int32 GDesiredChannelReserve = 0;
static FAutoConsoleVariableRef CVarDesiredChannelReserve(
	TEXT("tsrep.MaxDefaultChannelSize"),
	GDesiredChannelReserve,
	TEXT("Override for DefaultMaxChannelSize used by tsrep connections. <= 0 keeps the configured value. Values are clamped to [256, 65535]."));

static float GLocalPlayerIdResendTimeout = 15.0f;
static FAutoConsoleVariableRef CVarLocalPlayerIdResendTimeout(
	TEXT("tsrep.LocalPlayerIdResendTimeout"),
	GLocalPlayerIdResendTimeout,
	TEXT("Interval in seconds between LocalPlayerId recovery sends on an active connection. Set to 0 to disable resends. Default: 15.0"));

// The original reconnect safeguard documented a 2024 KiB grace window but initialized this value
// to 2024 bytes. Initial replication routinely exceeds 2 KiB, so a lost/reordered ID datagram made
// the client close its own otherwise healthy connection immediately after travel.
static constexpr int32 DefaultLocalPlayerIdZeroDataThresholdBytes = 2024 * 1024;
static int32 GLocalPlayerIdZeroDataThreshold = DefaultLocalPlayerIdZeroDataThresholdBytes;
static FAutoConsoleVariableRef CVarLocalPlayerIdZeroDataThreshold(
	TEXT("tsrep.LocalPlayerIdZeroDataThreshold"),
	GLocalPlayerIdZeroDataThreshold,
	TEXT("Received gameplay-data threshold in bytes before closing a client whose LocalPlayerId remains 0. Set to 0 to disable. Default: 2072576 (2024 KiB)."));

// A healthy intentional client close sends its reliable diagnostic RPC immediately before Unreal's
// NMT_CloseReason. Keeping this window short prevents a stale client report from legitimizing a
// later server kick or transport failure.
static constexpr double RemoteDisconnectConfirmationWindowSeconds = 5.0;

static FString SanitizeDisconnectField(const FString& InValue, const TCHAR* Fallback, const int32 MaxLength)
{
	FString Value = InValue;
	Value.TrimStartAndEndInline();
	Value.ReplaceInline(TEXT("\r"), TEXT(" "));
	Value.ReplaceInline(TEXT("\n"), TEXT(" "));
	Value.ReplaceInline(TEXT("\t"), TEXT(" "));
	while (Value.Contains(TEXT("  ")))
	{
		Value.ReplaceInline(TEXT("  "), TEXT(" "));
	}
	if (Value.IsEmpty())
	{
		Value = Fallback;
	}
	return Value.Left(MaxLength);
}
}

UGameNetConnection::UGameNetConnection(const FObjectInitializer& ObjectInitializer)
	: Super(ObjectInitializer)
{
	using namespace TsRep::NetConnection;

	const int32 ConfigValue = DefaultMaxChannelSize;
	int32 TargetValue = ConfigValue;

	if (GDesiredChannelReserve > 0)
	{
		TargetValue = FMath::Clamp(GDesiredChannelReserve, MinChannelReserve, HardChannelCap);
	}
	else
	{
		TargetValue = FMath::Clamp(ConfigValue, MinChannelReserve, HardChannelCap);
	}

	if (TargetValue != ConfigValue)
	{
		UE_LOG(LogNet, Warning, TEXT("[%s] Adjusted DefaultMaxChannelSize from %d to %d (tsrep.MaxDefaultChannelSize=%d)"),
			*GetClass()->GetName(), ConfigValue, TargetValue, GDesiredChannelReserve);
		DefaultMaxChannelSize = TargetValue;
	}
}

bool UGameNetConnection::SendValidPortToClient(
	const uint16 InPort,
	const uint64 InRequestNonce,
	const FGuid& InChallenge)
{
	FTsRepWriter Writer;
	Writer << TsRepWireCompat::EndpointChallengeMagic;
	Writer << TsRepWireCompat::EndpointChallengeVersion;
	Writer << FTsRep::Cache().ServerDSPort;
	Writer << InPort;
	Writer << FTsRep::Cache().ServerWatermark.Load();
	Writer << InRequestNonce;
	FGuid EndpointChallenge = InChallenge;
	Writer << EndpointChallenge;
	int32 BytesSent = 0;
	const bool bSent = FTsRep::Instance().SendTo(
		GetSocket(), Writer.GetBuffer(), Writer.GetDataSize(), BytesSent,
		*GetRemoteAddr()->Clone());
#if UE_BUILD_DEVELOPMENT
	if (FRmtBenchmarkCounters::bEnabled && bSent && BytesSent == Writer.GetDataSize())
	{
		FRmtBenchmarkCounters::RecordDatagram(BytesSent);
	}
#endif
	UE_LOG(LogNet, Log, TEXT("%s Port[%u] endpoint challenge Sent[Byte:%d] to %llu."),
		ANSI_TO_TCHAR(__FUNCTION__), InPort, BytesSent, LocalPlayerId);
	return bSent && BytesSent == Writer.GetDataSize();
}

void UGameNetConnection::InitBase(UNetDriver* InDriver, FSocket* InSocket, const FURL& InURL, EConnectionState InState,
	int32 InMaxPacket, int32 InPacketOverhead)
{
	DisconnectIntentReason.Reset();
	DisconnectIntentSource.Reset();
	DisconnectIntentTimeSeconds = 0.0;
	bDisconnectIntentExpected = false;
	RemoteDisconnectIntentReason.Reset();
	RemoteDisconnectIntentSource.Reset();
	RemoteDisconnectIntentTimeSeconds = 0.0;
	bDisconnectCleanupLogged = false;

	Super::InitBase(InDriver, InSocket, InURL, InState, InMaxPacket, InPacketOverhead);
}

void UGameNetConnection::InitRemoteConnection(UNetDriver* InDriver, FSocket* InSocket, const FURL& InURL,
                                              const FInternetAddr& InRemoteAddr, EConnectionState InState, int32 InMaxPacket, int32 InPacketOverhead)
{
	Super::InitRemoteConnection(InDriver, InSocket, InURL, InRemoteAddr, InState, InMaxPacket, InPacketOverhead);
	const UGameNetDriver* PrimaryDriver = Cast<UGameNetDriver>(InDriver);
	FTsRepEndpointKey PrimaryEndpoint;
	FString PrimaryError, PrimaryEvidence;
	// A dual-stack DS requires an IPv6 listener but may accept IPv4 clients. A client which
	// explicitly requests the IPv6 smoke path validates its remote family at bootstrap receive.
	if (!TsRepPrimaryIPv6::ValidateBeforeBootstrap(InSocket, GetRemoteAddr().Get(),
		PrimaryDriver && PrimaryDriver->RequiresPrimaryIPv6(), false, PrimaryEndpoint, PrimaryError, PrimaryEvidence))
	{
		TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::UnsupportedFamily, TEXT("primary_endpoint"));
		RecordDisconnectIntent(PrimaryError, TEXT("UGameNetConnection::InitRemoteConnection"), false);
		Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, PrimaryError));
		return;
	}
	UE_LOG(LogNet, Log, TEXT("TsRep.PrimaryBeforeBootstrap role=server %s bootstrap=not_sent"), *PrimaryEvidence);
	if (IsRunningDedicatedServer())
	{
		// Initialize the remaining connection state.
		#if WITH_DEV_AUTOMATION_TESTS
		const bool bI03 = TsRep::NetConnection::I03Enabled();
		LocalPlayerId = bI03 && TsRep::NetConnection::I03RegisteredPrimaries == 1
			? TsRep::NetConnection::I03FirstPlayerId
			: TsRep::NetConnection::AllocateOpaquePlayerId();
		#else
		LocalPlayerId = TsRep::NetConnection::AllocateOpaquePlayerId();
		#endif
		if (!LocalPlayerId)
		{
			RecordDisconnectIntent(TEXT("TsRep.PlayerIdentityExhausted"), TEXT("UGameNetConnection::InitRemoteConnection"), false);
			Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, DisconnectIntentReason));
			return;
		}
		TsRepPrimarySessionToken = TsRep::NetConnection::GeneratePrimarySessionToken();
		if (!TsRepPrimarySessionToken)
		{
			RecordDisconnectIntent(TEXT("TsRep.PrimarySessionNamespaceExhausted"), TEXT("UGameNetConnection::InitRemoteConnection"), false);
			Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, DisconnectIntentReason));
			return;
		}
		do
		{
			TsRepEndpointBootstrapSecret = FGuid::NewGuid();
		}
		while (!TsRepEndpointBootstrapSecret.IsValid());
		if (!EnsureAlways(FTsRep::Cache().RegisterPrimarySession(
			LocalPlayerId, TsRepPrimarySessionToken, TsRepEndpointBootstrapSecret, &PrimaryEndpoint)))
		{
			UE_LOG(LogNet, Error,
				TEXT("Failed to register primary session [%llu] for player [%llu]."),
				TsRepPrimarySessionToken, LocalPlayerId);
			RecordDisconnectIntent(TEXT("TsRep.PrimarySessionRegistrationFailed"), TEXT("UGameNetConnection::InitRemoteConnection"), false);
			Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, DisconnectIntentReason));
			return;
		}
		#if WITH_DEV_AUTOMATION_TESTS
		if (bI03)
		{
			++TsRep::NetConnection::I03RegisteredPrimaries;
			if (TsRep::NetConnection::I03RegisteredPrimaries == 1)
			{
				TsRep::NetConnection::I03FirstPlayerId = LocalPlayerId;
				TsRep::NetConnection::I03FirstPrimaryToken = TsRepPrimarySessionToken;
			}
			UE_LOG(LogNet, Display,
				TEXT("TsRep.Acceptance.I03PrimaryRegistered player=%llu primary=%llu ordinal=%u"),
				LocalPlayerId, TsRepPrimarySessionToken,
				TsRep::NetConnection::I03RegisteredPrimaries);
		}
		#endif
		if (FTsRepRunnable* Main = FTsRep::Thread()[ERepFun_Main]) Main->CacheNetConnection(this);
		TsRepIPv6Diagnostics::RecordPrimarySession(PrimaryEndpoint);
// Synchronize the state with the client.
		SendLocalPlayerIdToClient();
	}
}

void UGameNetConnection::SendLocalPlayerIdToClient()
{
	FTsRepWriter Writer;
	if (!TsRepClientWire::WriteBootstrap(Writer, LocalPlayerId, TsRepEndpointBootstrapSecret, TS_REP_ROUTER_PORT)) return;
	int32 BytesSent = 0;
	const bool bSent = FTsRep::Instance().SendTo(
		GetSocket(), Writer.GetBuffer(), Writer.GetDataSize(), BytesSent, *GetRemoteAddr()->Clone());
	if (bSent && BytesSent == Writer.GetDataSize())
	{
#if UE_BUILD_DEVELOPMENT
		if (FRmtBenchmarkCounters::bEnabled) FRmtBenchmarkCounters::RecordDatagram(BytesSent);
#endif
		LastLocalPlayerIdSendTimeSeconds = FPlatformTime::Seconds();
		UE_LOG(LogNet, Verbose, TEXT("Sent LocalPlayerId bootstrap [%llu] (%d bytes) to [%s]."),
			LocalPlayerId, BytesSent, *GetRemoteAddr()->ToString(true));
	}
	else
	{
		UE_LOG(LogNet, Warning, TEXT("Failed to send LocalPlayerId bootstrap [%llu] to [%s] (sent %d of %zu bytes)."),
			LocalPlayerId, *GetRemoteAddr()->ToString(true), BytesSent, Writer.GetDataSize());
	}
}

void UGameNetConnection::SendCriticalErrorToClient()
{
	FTsRepWriter Writer;
	Writer.WriteBit(true);
	int32 BytesSent = 0;
	[[maybe_unused]] const bool bSent = FTsRep::Instance().SendTo(
		GetSocket(), Writer.GetBuffer(), Writer.GetDataSize(), BytesSent, *GetRemoteAddr()->Clone());
#if UE_BUILD_DEVELOPMENT
	if (FRmtBenchmarkCounters::bEnabled && bSent && BytesSent == Writer.GetDataSize())
	{
		FRmtBenchmarkCounters::RecordDatagram(BytesSent);
	}
#endif
}

void UGameNetConnection::InitLocalConnection(UNetDriver* InDriver, FSocket* InSocket, const FURL& InURL,
                                             EConnectionState InState, int32 InMaxPacket, int32 InPacketOverhead)
{
	Super::InitLocalConnection(InDriver, InSocket, InURL, InState, InMaxPacket, InPacketOverhead);
	if (TsRepPrimarySessionToken == 0)
	{
		// Give the client-side primary connection a process-local identity too. A weak UObject pointer
		// rejects destruction/replacement, while this token also makes an accidentally reused object
		// lifecycle explicit to delayed bootstrap-incompatibility callbacks.
		TsRepPrimarySessionToken = TsRep::NetConnection::GeneratePrimarySessionToken();
		if (!TsRepPrimarySessionToken)
		{
			RecordDisconnectIntent(TEXT("TsRep.PrimarySessionNamespaceExhausted"), TEXT("UGameNetConnection::InitLocalConnection"), false);
			Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, DisconnectIntentReason));
			return;
		}
	}
	if (GetConnectionState() == USOCK_Closed)
	{
		return;
	}
	CachedURL = InURL;
	FTsRep::Thread().ClientInit(this, InSocket->GetPortNo(), CachedURL);
	const int32 TickRate = InDriver->GetNetServerMaxTickRate();
	FTsRepRunnable::DriverTickRate.Store(TickRate > 0 ? TickRate : 30);

	UE_LOG(LogNet, Log, TEXT("%s NetDriver[%s,%s] URL[%s] Socket[%s]."),
		ANSI_TO_TCHAR(__FUNCTION__),
		*InDriver->GetName(),
		*InDriver->NetDriverName.ToString(),
		*InURL.ToString(),
		*InSocket->GetDescription());
}

uint16 UGameNetConnection::GetTsRepPrimaryDSPort() const
{
	return CachedURL.Port > 0 && CachedURL.Port <= MAX_uint16
		? static_cast<uint16>(CachedURL.Port) : 0;
}

void UGameNetConnection::LowLevelSend(void* Data, int32 CountBits, FOutPacketTraits& Traits)
{
	using namespace TsRep::NetConnection;

	const double CurrentTime = FPlatformTime::Seconds();

	// The ID datagram is outside Unreal's reliable channel. Measure from the previous ID send,
	// not from ordinary replication traffic, so a busy connection still gets recovery sends.
	if (IsRunningDedicatedServer() && LocalPlayerId != 0 && GLocalPlayerIdResendTimeout > 0.0f)
	{
		if (LastLocalPlayerIdSendTimeSeconds <= 0.0 ||
			(CurrentTime - LastLocalPlayerIdSendTimeSeconds) >= GLocalPlayerIdResendTimeout)
		{
			SendLocalPlayerIdToClient();
		}
	}

	Super::LowLevelSend(Data, CountBits, Traits);
}

void UGameNetConnection::ReceivedRawPacket(void* Data, const int32 Count)
{
	using namespace TsRep::NetConnection;

	// A Close() can leave additional datagrams queued for this tick. Do not repeatedly close/log or
	// feed packets into an already closed connection.
	if (GetConnectionState() == USOCK_Closed)
	{
		return;
	}

	if (!IsRunningDedicatedServer() && LocalPlayerId != 0)
	{
		FTsRep::Cache().ClientReceivedRawPacketTimeSeconds = (uint32)FPlatformTime::Seconds();
	}
	// Bootstrap/challenge datagrams are server-to-client controls. A server-side client connection
	// (including one on a listen server) must never let peer input enter the client reconnect path.
	const bool bIsClientPrimaryConnection = Driver && Driver->ServerConnection == this;

	// Handle out-of-band control datagrams before applying the missing-ID gameplay-data guard. In
	// particular, the ID datagram that resolves the condition must never be the packet that triggers
	// the close merely because it arrived after queued replication data.
	if (Count == sizeof(uint8))
	{
		// Log an error.
		UE_LOG(LogNet, Error, TEXT("Received 1 Byte raw packet."));
// Gather connection statistics.
		FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
		return;
	}
	if (bIsClientPrimaryConnection && TsRepWireCompat::IsLegacyEndpointHelloFrame(Count))
	{
		// The old control packet carried no endpoint proof. Treating it as a Hello would restore the
		// same-NAT route-redirection vulnerability, so mixed versions fail closed and reconnect.
		UE_LOG(LogNet, Verbose, TEXT("Rejected legacy TsRep Hello without an endpoint challenge."));
		FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
		return;
	}
	TsRepWireCompat::FEndpointBootstrapFrame EndpointBootstrapFrame;
	const uint32 CompatibilityWindow = bIsClientPrimaryConnection
		? TsRepWireCompat::GetProtocolCompatibilityWindow()
		: 0;
	const TsRepWireCompat::EEndpointBootstrapFrameResult EndpointBootstrapResult =
		bIsClientPrimaryConnection
			? TsRepWireCompat::ParseEndpointBootstrapFrame(
				Data,
				Count,
				EndpointBootstrapFrame,
				CompatibilityWindow)
			: TsRepWireCompat::EEndpointBootstrapFrameResult::NotBootstrap;
	if (EndpointBootstrapResult ==
		TsRepWireCompat::EEndpointBootstrapFrameResult::Incompatible)
	{
		const uint32 MinimumCompatibleProtocol =
			TsRepWireCompat::GetMinimumCompatibleProtocolVersion(CompatibilityWindow);
		const uint32 MaximumCompatibleProtocol =
			TsRepWireCompat::GetMaximumCompatibleProtocolVersion(CompatibilityWindow);
		const uint32 ProtocolRevisionDistance = TsRepWireCompat::GetProtocolRevisionDistance(
			TsRepWireCompat::TsRepProtocolVersion, EndpointBootstrapFrame.ProtocolVersion);
		const uint32 ProtocolRevisionOverflow = TsRepWireCompat::GetProtocolRevisionOverflow(
			EndpointBootstrapFrame.ProtocolVersion, CompatibilityWindow);
		const uint32 RemoteProtocolVersion = EndpointBootstrapFrame.ProtocolVersion;
		const bool bMissingRequiredFeatures =
			(EndpointBootstrapFrame.FeatureBits & TsRepWireCompat::TsRepRequiredFeatureBitsV3) !=
			TsRepWireCompat::TsRepRequiredFeatureBitsV3;
		const bool bSupportsDetailedIncompatibleServerReason =
			(EndpointBootstrapFrame.FeatureBits & TsRepWireCompat::TsRepFeature_DetailedIncompatibleServerReason) != 0;
		UE_LOG(LogNet, Error,
			TEXT("Rejected incompatible TsRep endpoint bootstrap frame. Local protocol range [%u..%u], required features [0x%016llX], remote protocol [%u], features [0x%016llX], frame_revision [%u] (protocol/features zero when undecodable)."),
			MinimumCompatibleProtocol,
			MaximumCompatibleProtocol,
			static_cast<unsigned long long>(TsRepWireCompat::TsRepRequiredFeatureBitsV3),
			EndpointBootstrapFrame.ProtocolVersion,
			static_cast<unsigned long long>(EndpointBootstrapFrame.FeatureBits), EndpointBootstrapFrame.FrameVersion);
		FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
		if (FTsRep::IsValid())
		{
			FTsRepRunnable* ExpectedMainRunnable = FTsRep::Thread()[ERepFun_Main];
			const uint32 ExpectedClientSessionGeneration = ExpectedMainRunnable
				? ExpectedMainRunnable->GetClientSessionGeneration()
				: 0;
			const TWeakObjectPtr<UGameNetConnection> ExpectedConnection(this);
			const uint64 ExpectedPrimarySessionToken = TsRepPrimarySessionToken;
			AsyncTask(ENamedThreads::GameThread,
				[ExpectedConnection, ExpectedPrimarySessionToken, ExpectedMainRunnable,
					ExpectedClientSessionGeneration, bMissingRequiredFeatures,
					bSupportsDetailedIncompatibleServerReason,
					ProtocolRevisionDistance, ProtocolRevisionOverflow, CompatibilityWindow,
					MinimumCompatibleProtocol, MaximumCompatibleProtocol, RemoteProtocolVersion]()
			{
				UGameNetConnection* Connection = ExpectedConnection.Get();
				if (!Connection ||
					Connection->TsRepPrimarySessionToken != ExpectedPrimarySessionToken ||
					Connection->GetConnectionState() == USOCK_Closed ||
					!Connection->Driver || Connection->Driver->ServerConnection != Connection ||
					!FTsRep::IsValid())
				{
					return;
				}
				FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
				if (!MainRunnable || MainRunnable != ExpectedMainRunnable ||
					MainRunnable->IsPlayingReplay() ||
					!MainRunnable->TryCommitIncompatibleServerKick(
						ExpectedClientSessionGeneration, false))
				{
					return;
				}
				// Bootstrap rejection happens before secondary proof, so this is the one
				// intentionally session-less gate. TryCommit has released its mutex here.
				// Known full-size v2/v3 frames retain decoded protocol/feature diagnostics. Unknown
				// frame layouts retain only their frame revision and never install route state.
				const FString IncompatibleServerReason = bSupportsDetailedIncompatibleServerReason
					? FString::Printf(
						TEXT("ClientReturnToMainMenu IncompatibleServer ProtocolRevisionDistance=%u ProtocolRevisionOverflow=%u LocalProtocol=%u RemoteProtocol=%u CompatibilityWindow=%u CompatibleRangeMin=%u CompatibleRangeMax=%u ProtocolFeatureMismatch=%u"),
						ProtocolRevisionDistance,
						ProtocolRevisionOverflow,
						TsRepWireCompat::TsRepProtocolVersion,
						RemoteProtocolVersion,
						CompatibilityWindow,
						MinimumCompatibleProtocol,
						MaximumCompatibleProtocol,
						bMissingRequiredFeatures ? 1u : 0u)
					: TEXT("ClientReturnToMainMenu IncompatibleServer");
				FTsRepUtils::ExecToGameInstance(IncompatibleServerReason);
			});
		}
		return;
	}
	if (EndpointBootstrapResult ==
		TsRepWireCompat::EEndpointBootstrapFrameResult::Malformed)
	{
		UE_LOG(LogNet, Verbose,
			TEXT("Rejected malformed TsRep endpoint bootstrap frame length/content [%d]."), Count);
		FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
		return;
	}
	if (EndpointBootstrapResult == TsRepWireCompat::EEndpointBootstrapFrameResult::Valid)
	{
		if (LocalPlayerId != 0)
		{
			if (LocalPlayerId == EndpointBootstrapFrame.PlayerId &&
				TsRepEndpointBootstrapSecret == EndpointBootstrapFrame.Secret &&
				TsRepAdvertisedRouterPort == EndpointBootstrapFrame.RouterPort)
			{
				// Recovery sends are intentionally periodic because this out-of-band UDP datagram
				// has no ACK. An exact duplicate must not reset a completed secondary handshake.
				AccumulatedDataWhilePlayerIdZero = 0;
				FTsRep::Cache().ClientReceivedRawPacketTimeSeconds =
					(uint32)FPlatformTime::Seconds();
				FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawAddress"));
				UE_LOG(LogNet, Verbose,
					TEXT("Ignored duplicate LocalPlayerId bootstrap [%llu]."), LocalPlayerId);
				return;
			}

			// A primary connection's identity and credential are immutable. Replacement sessions
			// receive a new UGameNetConnection, so an in-place mutation is never legitimate.
			UE_LOG(LogNet, Warning,
				TEXT("Rejected changed LocalPlayerId bootstrap on an initialized primary connection."));
			FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
			return;
		}

		FTsRepRunnable* MainRunnable = FTsRep::Thread()[ERepFun_Main];
		if (!MainRunnable || !MainRunnable->BeginClientPrimarySession(this))
		{
			UE_LOG(LogNet, Error, TEXT("Failed to install a new endpoint bootstrap credential."));
			FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
			return;
		}

		const auto RemoteAddress = GetRemoteAddr();
		const UGameNetDriver* PrimaryDriver = Cast<UGameNetDriver>(GetDriver());
		const bool bRequireIPv6 = PrimaryDriver && PrimaryDriver->RequiresPrimaryIPv6();
		FTsRepEndpointKey RouterEndpoint;
		FString PrimaryError, PrimaryEvidence;
		if (!TsRepPrimaryIPv6::ValidateBeforeBootstrap(GetSocket(), RemoteAddress.Get(),
			bRequireIPv6, bRequireIPv6, RouterEndpoint, PrimaryError, PrimaryEvidence))
		{
			TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::UnsupportedFamily, TEXT("primary_endpoint"));
			UE_LOG(LogNet, Error, TEXT("Rejecting router bootstrap: %s"), *PrimaryError);
			RecordDisconnectIntent(PrimaryError, TEXT("UGameNetConnection::ReceivedRawPacket"), false);
			Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, DisconnectIntentReason));
			return;
		}
		UE_LOG(LogNet, Log, TEXT("TsRep.PrimaryBeforeBootstrap role=client %s bootstrap=not_installed"), *PrimaryEvidence);
		const uint16 PrimaryDSPort = GetTsRepPrimaryDSPort();
		if (PrimaryDSPort == 0)
		{
			RecordDisconnectIntent(TEXT("TsRep.InvalidPrimaryDSPort"), TEXT("UGameNetConnection::ReceivedRawPacket"), false);
			Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, DisconnectIntentReason));
			return;
		}
		// The router is reached at the primary connection's resolved address on the router's
		// well-known port. Build the canonical key once and hand the Rep thread an immutable
		// snapshot: the family travels with the endpoint and no string is parsed downstream.
		// Loopback is permitted here because this is the client's own destination, derived from
		// the already-authenticated primary connection (and single-machine development needs it);
		// the plan's loopback restriction applies to source admission, not to this destination.
		if (!MainRunnable->InstallEndpointBootstrapSecret(EndpointBootstrapFrame.Secret))
		{
			RecordDisconnectIntent(TEXT("TsRep.BootstrapCredentialRejected"), TEXT("UGameNetConnection::ReceivedRawPacket"), false);
			Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, DisconnectIntentReason));
			return;
		}
		MainRunnable->SetClientPlayerId(EndpointBootstrapFrame.PlayerId);
		LocalPlayerId = EndpointBootstrapFrame.PlayerId;
		TsRepEndpointBootstrapSecret = EndpointBootstrapFrame.Secret;
		TsRepAdvertisedRouterPort = EndpointBootstrapFrame.RouterPort;
		TsRepIPv6Diagnostics::RecordPrimarySession(RouterEndpoint);
		AccumulatedDataWhilePlayerIdZero = 0;
		FTsRep::Cache().ClientReceivedRawPacketTimeSeconds = (uint32)FPlatformTime::Seconds();
		UE_LOG(LogNet, Log,
			TEXT("Accepted opaque PlayerId [%llu] primary_family=IPv%u endpoint=[%s] protocol=%u features=0x%llX adapter=none IPv6Enabled=%u"),
			LocalPlayerId, RouterEndpoint.IsIPv6() ? 6u : 4u, *RouterEndpoint.ToString(),
			EndpointBootstrapFrame.ProtocolVersion, EndpointBootstrapFrame.FeatureBits, TsRepSocket::IsIPv6Enabled() ? 1u : 0u);
		// A hostname has no early literal-address init, so the rep-thread cache can still be zero
		// (or belong to a predecessor). The immutable primary URL owns this routing port.
		MainRunnable->PushInitRouterSocket(RouterEndpoint, PrimaryDSPort, this, EndpointBootstrapFrame.RouterPort);
		FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawAddress"));
		return;
	}
	TsRepWireCompat::FEndpointChallengeFrame EndpointChallengeFrame;
	const TsRepWireCompat::EEndpointChallengeFrameResult EndpointChallengeResult =
		bIsClientPrimaryConnection
			? TsRepWireCompat::ParseEndpointChallengeFrame(
				Data,
				Count,
				GetTsRepPrimaryDSPort(),
				EndpointChallengeFrame)
			: TsRepWireCompat::EEndpointChallengeFrameResult::NotChallenge;
	if (EndpointChallengeResult ==
		TsRepWireCompat::EEndpointChallengeFrameResult::Malformed)
	{
		UE_LOG(LogNet, Verbose, TEXT("Rejected malformed TsRep endpoint challenge frame length/content [%d]."), Count);
		FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
		return;
	}
	if (EndpointChallengeResult == TsRepWireCompat::EEndpointChallengeFrameResult::Valid)
	{
		FTsRepRunnable* Main = FTsRep::Thread()[ERepFun_Main];
		if (!Main) return;
		Main->HandleHelloFromServer(
			EndpointChallengeFrame.ObservedPort,
			EndpointChallengeFrame.RequestNonce,
			EndpointChallengeFrame.Watermark,
			EndpointChallengeFrame.Challenge);
		UE_LOG(LogNet, Log, TEXT("Received Raw Hello Code from the Server [%u] with endpoint challenge."),
			EndpointChallengeFrame.ObservedPort);
		FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawHello"));
		return;
	}
	if (bIsClientPrimaryConnection && Count == sizeof(uint64))
	{
		// The former raw uint64 player-id frame carried no credential. Do not let a mixed-version
		// server silently bootstrap the public secondary channel without authentication.
		UE_LOG(LogNet, Verbose, TEXT("Rejected legacy raw LocalPlayerId frame."));
		FTsRepStatUtils::UpdateReceivedRecordCount(TEXT("RawErrors"));
		return;
	}

	// Track only gameplay data received before the out-of-band LocalPlayerId datagram. The threshold
	// remains a final safeguard for genuinely broken handshakes, with the intended 2024 KiB grace.
	if (!IsRunningDedicatedServer() && LocalPlayerId == 0 && GLocalPlayerIdZeroDataThreshold > 0)
	{
		AccumulatedDataWhilePlayerIdZero += Count;
		if (AccumulatedDataWhilePlayerIdZero >= GLocalPlayerIdZeroDataThreshold)
		{
			const FString Reason = FString::Printf(
				TEXT("TsRep.LocalPlayerIdMissing ReceivedBytes=%lld ThresholdBytes=%d"),
				AccumulatedDataWhilePlayerIdZero, GLocalPlayerIdZeroDataThreshold);
			UE_LOG(LogNet, Error, TEXT("LocalPlayerId remains 0 after receiving %lld bytes of gameplay data (threshold: %d bytes). Closing the connection."),
				AccumulatedDataWhilePlayerIdZero, GLocalPlayerIdZeroDataThreshold);
			RecordDisconnectIntent(Reason, TEXT("UGameNetConnection::ReceivedRawPacket"), false);
			Close(UE::Net::FNetCloseResult(ENetCloseResult::Extended, Reason));
			return;
		}
	}

	Super::ReceivedRawPacket(Data, Count);
}

void UGameNetConnection::ReceivedPacket(FBitReader& Reader, bool bIsReinjectedPacket, bool bDispatchPacket)
{
	const bool bObserve = IsRunningDedicatedServer() && Driver && LocalPlayerId &&
		GetConnectionState() == USOCK_Open && Driver->IsSendingImmediateAcks();
	if (!bObserve)
	{
		bIdlePrimaryAck = false;
		Super::ReceivedPacket(Reader, bIsReinjectedPacket, bDispatchPacket);
		return;
	}
	// Observe decoded packets including reinjection. Raw packet counts also
	// advance for explicit NAKs, which must never start an idle ACK delay.
	const auto* Before = GetDriver();
	const auto Acks = Before->OutTotalAcks;
	const auto Bunches = Before->InTotalBunches;
	const auto Lost = Before->InTotalPacketsLost;
	const auto LostOut = Before->OutTotalPacketsLost;
	const bool bPending = TimeSensitive;
	Super::ReceivedPacket(Reader, bIsReinjectedPacket, bDispatchPacket);
	bIdlePrimaryAck = GetDriver() == Before && TimeSensitive &&
		TsRepIdleAck::IsIdle(bPending, bIdlePrimaryAck, Before->OutTotalAcks == Acks + 1u,
			Before->InTotalBunches != Bunches, Before->InTotalPacketsLost != Lost || Before->OutTotalPacketsLost != LostOut);
}

void UGameNetConnection::FlushNet(bool bIgnoreSimulation)
{
	static TAutoConsoleVariable<float> IdleInterval(TEXT("tsrep.IdleAckInterval"), .05f,
		TEXT("Minimum interval in seconds between empty primary ACK replies on an idle dedicated server. Zero disables."));
	// Leave TimeSensitive set so the next connection tick retries. Any
	// queued gameplay, loss, close or forced flush takes the normal path.
	if (bIdlePrimaryAck && Driver && GetConnectionState() == USOCK_Open &&
		TsRepIdleAck::CanWait(TimeSensitive, SendBuffer.GetNumBits() != 0, bIgnoreSimulation,
			Driver->GetElapsedTime() - LastSendTime, FMath::Clamp(IdleInterval.GetValueOnAnyThread(), 0.f, .05f)))
	{
		return;
	}
	bIdlePrimaryAck = false;
	Super::FlushNet(bIgnoreSimulation);
}

void UGameNetConnection::RecordDisconnectIntent(const FString& InReason, const TCHAR* InSource, const bool bInExpected)
{
	using namespace TsRep::NetConnection;

	const FString SanitizedReason = SanitizeDisconnectField(
		InReason, TEXT("DisconnectCause.Unspecified"), 512);
	const FString SanitizedSource = SanitizeDisconnectField(
		InSource != nullptr ? FString(InSource) : FString(), TEXT("UnknownSource"), 128);

	if (!DisconnectIntentReason.IsEmpty())
	{
		if (DisconnectIntentReason != SanitizedReason || DisconnectIntentSource != SanitizedSource)
		{
			UE_LOG(LogNet, Log,
				TEXT("[DisconnectTrace] Phase=AdditionalIntent Side=%s PlayerId=%llu SessionToken=%llu RootKind=%s RootSource='%s' RootReason='%s' AdditionalKind=%s AdditionalSource='%s' AdditionalReason='%s'"),
				IsRunningDedicatedServer() ? TEXT("Server") : TEXT("Client"),
				LocalPlayerId, TsRepPrimarySessionToken,
				bDisconnectIntentExpected ? TEXT("Expected") : TEXT("Failure"),
				*DisconnectIntentSource, *DisconnectIntentReason,
				bInExpected ? TEXT("Expected") : TEXT("Failure"), *SanitizedSource, *SanitizedReason);
		}
		return;
	}

	DisconnectIntentReason = SanitizedReason;
	DisconnectIntentSource = SanitizedSource;
	DisconnectIntentTimeSeconds = FPlatformTime::Seconds();
	bDisconnectIntentExpected = bInExpected;
	UE_LOG(LogNet, Warning,
		TEXT("[DisconnectTrace] Phase=Intent Side=%s Kind=%s PlayerId=%llu SessionToken=%llu Source='%s' Reason='%s' State=%s Remote='%s'"),
		IsRunningDedicatedServer() ? TEXT("Server") : TEXT("Client"),
		bDisconnectIntentExpected ? TEXT("Expected") : TEXT("Failure"),
		LocalPlayerId, TsRepPrimarySessionToken, *DisconnectIntentSource, *DisconnectIntentReason,
		LexToString(GetConnectionState()),
		GetRemoteAddr().IsValid() ? *GetRemoteAddr()->ToString(true) : TEXT("None"));
}

void UGameNetConnection::RecordRemoteDisconnectIntent(const FString& InReason, const TCHAR* InSource)
{
	using namespace TsRep::NetConnection;

	const FString SanitizedReason = SanitizeDisconnectField(
		InReason, TEXT("Client.ReportedDisconnect.Unspecified"), 512);
	const FString SanitizedSource = SanitizeDisconnectField(
		InSource != nullptr ? FString(InSource) : FString(), TEXT("UnknownRemoteSource"), 128);

	if (!RemoteDisconnectIntentReason.IsEmpty())
	{
		if (RemoteDisconnectIntentReason != SanitizedReason || RemoteDisconnectIntentSource != SanitizedSource)
		{
			UE_LOG(LogNet, Log,
				TEXT("[DisconnectTrace] Phase=AdditionalRemoteIntent Side=Server PlayerId=%llu SessionToken=%llu RootSource='%s' RootReason='%s' AdditionalSource='%s' AdditionalReason='%s' ClientProvided=1"),
				LocalPlayerId, TsRepPrimarySessionToken,
				*RemoteDisconnectIntentSource, *RemoteDisconnectIntentReason,
				*SanitizedSource, *SanitizedReason);
		}
		return;
	}

	RemoteDisconnectIntentReason = SanitizedReason;
	RemoteDisconnectIntentSource = SanitizedSource;
	RemoteDisconnectIntentTimeSeconds = FPlatformTime::Seconds();
	UE_LOG(LogNet, Warning,
		TEXT("[DisconnectTrace] Phase=RemoteIntent Side=Server Kind=RemoteReported PlayerId=%llu SessionToken=%llu Source='%s' Reason='%s' State=%s Remote='%s' ClientProvided=1"),
		LocalPlayerId, TsRepPrimarySessionToken,
		*RemoteDisconnectIntentSource, *RemoteDisconnectIntentReason,
		LexToString(GetConnectionState()),
		GetRemoteAddr().IsValid() ? *GetRemoteAddr()->ToString(true) : TEXT("None"));
}

double UGameNetConnection::GetRemoteDisconnectIntentAgeSeconds() const
{
	return RemoteDisconnectIntentTimeSeconds > 0.0
		? FMath::Max(0.0, FPlatformTime::Seconds() - RemoteDisconnectIntentTimeSeconds)
		: -1.0;
}

bool UGameNetConnection::IsRemoteDisconnectIntentConfirmed() const
{
	const double ReportAgeSeconds = GetRemoteDisconnectIntentAgeSeconds();
	return !RemoteDisconnectIntentReason.IsEmpty() && !AnalyticsVars.ClientCloseReasons.IsEmpty() &&
		ReportAgeSeconds >= 0.0 && ReportAgeSeconds <= TsRep::NetConnection::RemoteDisconnectConfirmationWindowSeconds;
}

void UGameNetConnection::CleanUp()
{
	if (!bDisconnectCleanupLogged)
	{
		bDisconnectCleanupLogged = true;
		const double NowSeconds = FPlatformTime::Seconds();
		const double SecondsSinceReceive = LastReceiveRealtime > 0.0
			? FMath::Max(0.0, NowSeconds - LastReceiveRealtime)
			: -1.0;
		const double SecondsSinceIntent = DisconnectIntentTimeSeconds > 0.0
			? FMath::Max(0.0, NowSeconds - DisconnectIntentTimeSeconds)
			: -1.0;
		const double SecondsSinceRemoteIntent = RemoteDisconnectIntentTimeSeconds > 0.0
			? FMath::Max(0.0, NowSeconds - RemoteDisconnectIntentTimeSeconds)
			: -1.0;
		const FString LocalCloseReason = AnalyticsVars.CloseReason.IsValid()
			? AnalyticsVars.CloseReason->DynamicToString(UE::Net::ENetResultString::WithChain)
			: TEXT("None");
		const FString RemoteCloseReasons = AnalyticsVars.ClientCloseReasons.IsEmpty()
			? TEXT("None")
			: FString::Join(AnalyticsVars.ClientCloseReasons, TEXT(","));
		const bool bHasGameIntent = !DisconnectIntentReason.IsEmpty();
		const bool bHasRemoteReport = !RemoteDisconnectIntentReason.IsEmpty();
		const bool bHasRemoteCloseReason = !AnalyticsVars.ClientCloseReasons.IsEmpty();
		const bool bRemoteReportConfirmed = IsRemoteDisconnectIntentConfirmed();
		const TCHAR* CloseKind = bHasGameIntent
			? (bDisconnectIntentExpected ? TEXT("Expected") : TEXT("Failure"))
			: (bRemoteReportConfirmed ? TEXT("Expected")
				: (bHasRemoteReport || bHasRemoteCloseReason ? TEXT("RemoteReported") : TEXT("UnattributedOrTransport")));
		const FString EffectiveReason = bHasGameIntent
			? DisconnectIntentReason
			: (bHasRemoteReport ? RemoteDisconnectIntentReason
				: (bHasRemoteCloseReason ? RemoteCloseReasons : LocalCloseReason));
		const FString EffectiveSource = bHasGameIntent
			? DisconnectIntentSource
			: (bHasRemoteReport ? RemoteDisconnectIntentSource : TEXT("None"));

		UE_LOG(LogNet, Warning,
			TEXT("[DisconnectTrace] Phase=NetConnectionCleanup Side=%s Kind=%s PlayerId=%llu SessionToken=%llu Source='%s' Reason='%s' LocalClose='%s' RemoteClose='%s' RemoteReport='%s' RemoteReportSource='%s' RemoteReportConfirmed=%d State=%s Remote='%s' Driver='%s' PC='%s' Owner='%s' SinceIntent=%.3fs SinceRemoteReport=%.3fs SinceReceive=%.3fs InPackets=%d OutPackets=%d InLost=%d OutLost=%d"),
			IsRunningDedicatedServer() ? TEXT("Server") : TEXT("Client"), CloseKind,
			LocalPlayerId, TsRepPrimarySessionToken,
			*EffectiveSource, *EffectiveReason,
			*LocalCloseReason, *RemoteCloseReasons,
			bHasRemoteReport ? *RemoteDisconnectIntentReason : TEXT("None"),
			bHasRemoteReport ? *RemoteDisconnectIntentSource : TEXT("None"),
			bRemoteReportConfirmed, LexToString(GetConnectionState()),
			GetRemoteAddr().IsValid() ? *GetRemoteAddr()->ToString(true) : TEXT("None"),
			Driver ? *Driver->GetDescription() : TEXT("None"),
			PlayerController ? *PlayerController->GetName() : TEXT("None"),
			OwningActor ? *OwningActor->GetName() : TEXT("None"),
			SecondsSinceIntent, SecondsSinceRemoteIntent, SecondsSinceReceive,
			InTotalPackets, OutTotalPackets, InTotalPacketsLost, OutTotalPacketsLost);
	}

	// Cleanup can run after world travel, when the same process has a new driver
	// and a different player/session namespace. Never mutate the replacement cache.
	const UGameNetDriver* Owner = Cast<UGameNetDriver>(GetDriver());
	Super::CleanUp();
	ReplicatedActors.Empty();
	if (!Owner || FTsRep::Cache().NetDriver != Owner || !FTsRep::IsValid())
	{
		return;
	}

	const bool bIsLatestPrimarySession = !IsRunningDedicatedServer() ||
		(LocalPlayerId > 0 && FTsRep::Cache().BeginPrimarySessionCleanup(
			LocalPlayerId, TsRepPrimarySessionToken));
	if (LocalPlayerId > 0 && bIsLatestPrimarySession)
	{
		FTsRepUtils::RemoveLocation(LocalPlayerId);
		// The rep-thread disconnect fan-out clears its own relevancy state, but these membership and
		// component-revision indexes are game-thread-owned. Retire them here under the same primary-
		// session guard so a late cleanup from an older connection cannot erase a replacement session.
		FTsRep::Instance().ClearPlayerRelevancyTracking(LocalPlayerId);
	}

	// Only perform runtime-specific cleanup when the engine is actually running
	// This prevents access violations during cooking or other compile-time processes
	if (GIsRunning)
	{
		if (IsRunningDedicatedServer())
		{
			// Bridge the game-thread disconnect into the rep-thread player registry. Without this, an
			// unexpected disconnect (or server kick / map travel) of an already-handshook player never
			// reaches the per-thread FServerBroadcastClientsData singletons: the handshake-timeout path
			// does not fire (handshake already finished) and the "Found no Client socket" self-heal only
			// fires when Main tries to send to the ghost, which never happens once the player's actors
			// are gone. The entry then lingers as a ghost in every per-thread singleton, keeping
			// players=N and the WS debugger stream alive for a client that is offline. Push the full
			// disconnect cleanup to Main; RemoveClientConnection fans the remove out to all rep threads
			// and also clears the player's TsRepArchives / relevancy / NetGUID (which are otherwise
			// leaked too, as RemoveClientConnection is the only cleaner of those). Guarded so a repeat
			// CleanUp is a no-op; RemoveClientConnection is idempotent regardless.
			if (LocalPlayerId > 0 && bIsLatestPrimarySession && !bRepDisconnectDispatched)
			{
				bRepDisconnectDispatched = true;
				bool bI03CleanupDelayed = false;
				#if WITH_DEV_AUTOMATION_TESTS
				if (TsRep::NetConnection::I03Enabled() &&
					LocalPlayerId == TsRep::NetConnection::I03FirstPlayerId &&
					TsRepPrimarySessionToken == TsRep::NetConnection::I03FirstPrimaryToken)
				{
					FString ReleaseFile;
					FParse::Value(FCommandLine::Get(), TEXT("TsRepAcceptanceI03CleanupReleaseFile="), ReleaseFile);
					if (!ReleaseFile.IsEmpty())
					{
						const uint64 CapturedPlayer = LocalPlayerId;
						const uint64 CapturedPrimary = TsRepPrimarySessionToken;
						const double HeldAt = FPlatformTime::Seconds();
						UE_LOG(LogNet, Display,
							TEXT("TsRep.Acceptance.I03CleanupHeld player=%llu primary=%llu"),
							CapturedPlayer, CapturedPrimary);
						FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda(
							[CapturedPlayer, CapturedPrimary, ReleaseFile, HeldAt](float)
							{
								const bool bRequested = IFileManager::Get().FileExists(*ReleaseFile);
								const bool bTimedOut = FPlatformTime::Seconds() - HeldAt >= 60.0;
								if (!bRequested && !bTimedOut) return true;
								if (FTsRep::IsValid())
								{
									PushCommonPendingDataWith2Params(
										C_GameThreadDisconnectClient, CapturedPlayer, CapturedPrimary,
										ERepFun_Main);
								}
								UE_LOG(LogNet, Display,
									TEXT("TsRep.Acceptance.I03CleanupReleased player=%llu primary=%llu requested=%d timed_out=%d queued=%d"),
									CapturedPlayer, CapturedPrimary, bRequested, bTimedOut,
									FTsRep::IsValid());
									return false;
							}), 0.1f);
						bI03CleanupDelayed = true;
					}
				}
				#endif
				if (!bI03CleanupDelayed)
				{
					PushCommonPendingDataWith2Params(
						C_GameThreadDisconnectClient,
						LocalPlayerId,
						TsRepPrimarySessionToken,
						ERepFun_Main);
				}
			}
		}
		else
		{
			// The owning driver joins workers when it releases the primary socket.
			LocalPlayerId = 0;
		}
	}
}

void UGameNetConnection::SyncActorRelevancy()
{
	check(IsInGameThread());
	// The primary channel can open before the secondary handshake finishes. A
	// reconnect also discards per-player acknowledgements and worker relevancy.
	// Publish the current channel set once per authenticated route generation.
	FTsRepEndpointLifecycleState Route;
	if (!FTsRep::Cache().GetEndpointLifecycleState(LocalPlayerId, Route) ||
		!Route.bRouteActive || Route.PrimarySessionToken != TsRepPrimarySessionToken)
	{
		return;
	}
	FTsRepInstance& Rep = FTsRep::Instance();
	if (ReplicatedRouteGeneration != Route.Generation)
	{
		Rep.ClearPlayerRelevancyTracking(LocalPlayerId);
		ReplicatedActors.Reset();
		ReplicatedRouteGeneration = Route.Generation;
	}
	for (auto It = ReplicatedActors.CreateIterator(); It; ++It)
	{
		UActorChannel* Channel = FindActorChannelRef(It.Key());
		if (!It.Key().IsValid() || !Channel || Channel->Closing)
		{
			Rep.RemovePlayerObjRelevancy(LocalPlayerId, It.Value());
			It.RemoveCurrent();
		}
	}
	for (const auto& Pair : ActorChannelMap())
	{
		AActor* Actor = Pair.Key.Get();
		if (!Actor || !Pair.Value || Pair.Value->Closing)
		{
			continue;
		}
		ITsRepExecObject* Exec = Cast<ITsRepExecObject>(Actor);
		if (!Exec || !Exec->IsRegisterFinish())
		{
			continue;
		}
		if (ReplicatedActors.Contains(Pair.Key))
		{
			Rep.EnsurePlayerActorRelevancy(LocalPlayerId, Actor);
		}
		else
		{
			ReplicatedActors.Add(Pair.Key, FTsRepUtils::GetUniqueID(Actor));
			Rep.SavePlayerActorRelevancy(LocalPlayerId, Actor, true);
		}
	}
}

FString UGameNetConnection::ToString()
{
	FString Details;

    // Using FString::Printf for individual lines and += to build the complete string
    Details += TEXT("=== NetConnection Details ===\n");
	Details += FString::Printf(TEXT("Name: %s\n"), *GetName());
    Details += FString::Printf(TEXT("Connection State: %d\n"), this->GetConnectionState());
    Details += FString::Printf(TEXT("Driver: %s\n"), Driver ? *Driver->GetName() : TEXT("None"));
    Details += FString::Printf(TEXT("URL: %s\n"), *URL.ToString());

    // Connection properties
    Details += FString::Printf(TEXT("Current NetSpeed: %d\n"), CurrentNetSpeed);
    Details += FString::Printf(TEXT("Max Packet Size: %d\n"), MaxPacket);
    Details += FString::Printf(TEXT("Last received time: %.2f\n"), LastReceiveTime);
    Details += FString::Printf(TEXT("Time connected: %.2f\n"), this->LastReceiveTime - this->GetConnectTime());

    // Channel information
    Details += FString::Printf(TEXT("Num open channels: %d\n"), OpenChannels.Num());

// Build the connection statistics report.
    Details += FString::Printf(TEXT("Packets sent: %d\n"), OutPackets);
    Details += FString::Printf(TEXT("Packets received: %d\n"), InPackets);
    Details += FString::Printf(TEXT("Bytes sent: %d\n"), OutBytes);
    Details += FString::Printf(TEXT("Bytes received: %d\n"), InBytes);

    // Connection quality metrics
    Details += FString::Printf(TEXT("Ping: %.2f ms\n"), AvgLag * 1000.0f);

    // Address information
    if (GetRemoteAddr())
    {
        Details += FString::Printf(TEXT("Remote Address: %s\n"), *GetRemoteAddr()->ToString(true));
    }

    Details += TEXT("=== End NetConnection Details ===");

    return Details;
}
