// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsPlayerControllerBase.h"
#include "TimerManager.h"

#include "Engine/PackageMapClient.h"
#include "Net/UnrealNetwork.h"
#include "RepUtils.h"
#include "GameFramework/GameModeBase.h"
#include "HAL/IConsoleManager.h"

namespace
{
// EnableNetProfile controls these stats CVars for the server and, optionally, the client receiver:
//   tsrep.IsTsRepThreadStatEnabled  - copy server stats to the game thread (DS), always toggled
//   tsrep.WsDebug.Enable             - built-in WebSocket servers (server 9876 and client 9877), always toggled
//   tsrep.ClientBandwidthProfile.Enable - per-bunch client receiver capture for the Client RX panel,
//     toggled only when bIncludeClientCapture is true. Without ClientPort (ClientPort == 0), pass false
//     to enable only the server; DisableNetProfile always passes true for a clean shutdown.
// Setting a CVar triggers its OnChanged callback, so no extra notification is needed.
// ClientBandwidthProfile.Enable is a no-op on the DS because receiver capture and its ticker run only on clients.
	void SetNetProfileCVars(bool bEnable, bool bIncludeClientCapture)
	{
		const int32 Value = bEnable ? 1 : 0;
		if (IConsoleVariable* StatCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.IsTsRepThreadStatEnabled")))
		{
			StatCVar->Set(Value, ECVF_SetByConsole);
		}
		if (IConsoleVariable* WsCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.WsDebug.Enable")))
		{
			WsCVar->Set(Value, ECVF_SetByConsole);
		}
		if (bIncludeClientCapture)
		{
			if (IConsoleVariable* ClientBwCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.ClientBandwidthProfile.Enable")))
			{
				ClientBwCVar->Set(Value, ECVF_SetByConsole);
			}
		}
	}

// Set the listen ports for the built-in WebSocket servers (one server and one client port).
// Apply only valid ports (1-65535); zero keeps the current CVar value. The port is read when
// the listen Socket is created, so set it before enabling the debugger.
	void SetNetProfilePort(int32 ServerPort, int32 ClientPort)
	{
		if (ServerPort > 0 && ServerPort <= 65535)
		{
			if (IConsoleVariable* PortCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.WsDebug.Port")))
			{
				PortCVar->Set(ServerPort, ECVF_SetByConsole);
			}
		}
		if (ClientPort > 0 && ClientPort <= 65535)
		{
			if (IConsoleVariable* ClientPortCVar = IConsoleManager::Get().FindConsoleVariable(TEXT("tsrep.WsDebug.ClientPort")))
			{
				ClientPortCVar->Set(ClientPort, ECVF_SetByConsole);
			}
		}
	}

// Set the server data-frame filter CVars from EnableNetProfile's StreamMask.
	//   bit0 Stats / bit1 PlayerPings / bit2 BandwidthRecords
// Client receiver frames (ClientBandwidthRecords) are not in this mask. The client process
// controls them with tsrep.WsDebug.SendClientBandwidthRecords; the DS has no such stream.
	void SetNetProfileStreamMask(int32 StreamMask)
	{
		auto SetBit = [](const TCHAR* CVarName, bool bOn)
		{
			if (IConsoleVariable* CVar = IConsoleManager::Get().FindConsoleVariable(CVarName))
			{
				CVar->Set(bOn ? 1 : 0, ECVF_SetByConsole);
			}
		};
		SetBit(TEXT("tsrep.WsDebug.SendStats"),            (StreamMask & 0x1) != 0);
		SetBit(TEXT("tsrep.WsDebug.SendPlayerPings"),      (StreamMask & 0x2) != 0);
		SetBit(TEXT("tsrep.WsDebug.SendBandwidthRecords"),(StreamMask & 0x4) != 0);
	}
}

GENERATED_NS_BODY(ATsPlayerControllerBase)

void ATsPlayerControllerBase::PostActorCreated()
{
	FTsRepBpUtils::PropertyRegister(this);
	Super::PostActorCreated();
}

void ATsPlayerControllerBase::PreClientTravel(const FString& PendingURL, ETravelType TravelType, bool bIsSeamlessTravel)
{
	Super::PreClientTravel(PendingURL, TravelType, bIsSeamlessTravel);
}

void ATsPlayerControllerBase::SetPawn(APawn* InPawn)
{
	Super::SetPawn(InPawn);
	if (IsRunningDedicatedServer() &&
		InPawn)
	{
		// Cache this Pawn to Player UniqueId Hashmap for Re-use.
		FTsRepRunnable::SaveConnectionToObjUniqueId(FTsRepUtils::GetUniqueNumberFromObj(this), FTsRepUtils::GetUniqueID(InPawn));
	}
}

void ATsPlayerControllerBase::PreReplication(IRepChangedPropertyTracker& ChangedPropertyTracker)
{
	Super::PreReplication(ChangedPropertyTracker);
	if (APawn* OwnerPawn = GetPawn();
		OwnerPawn && (!Cast<ITsRepExecObject>(OwnerPawn) || !OwnerPawn->GetIsReplicated()))
	{
		// TsRep pawn/character bases save the player grid from SaveRepMovement. Keep this path only
		// as the fallback for non-TsRep pawns so each player has one game-thread writer.
		auto PlayerUniqueId = FTsRepUtils::GetUniqueNumberFromNetConnection(GetNetConnection());
		// Save to Grid.
		bool OutNeibourHoodChanged = false;
		TSet<uint32> OutOpObjs;
		FTsRepUtils::SavePlayerLocation(PlayerUniqueId, OwnerPawn->GetActorLocation(), OutNeibourHoodChanged, OutOpObjs);
		if (OutNeibourHoodChanged)
		{
			FTsRepUtils::BroadcastNeibourHoodChanged(GetWorld(), OutOpObjs);
		}
	}
}

void ATsPlayerControllerBase::DestroySpectatorPawn()
{
	Super::DestroySpectatorPawn();
}

void ATsPlayerControllerBase::EnableNetProfile(int32 ServerPort, int32 ClientPort, int32 StreamMask)
{
// Enable network performance analysis in one call. The server is always enabled; the client
// receiver (Client RX) is enabled only when ClientPort > 0. One argument or ClientPort == 0
// enables the server only. Set ports first because listen Sockets read them on creation.
// StreamMask selects server frames (bit0 Stats, bit1 PlayerPings, bit2 BandwidthRecords); 0xFF
// means all. Set it before enabling so the first broadcast tick uses the selected set.
	//
// If already enabled, stop it before restarting with new ports. The WebSocket server polls
// tsrep.WsDebug.Enable on its own thread, so disabling is asynchronous: the old listen Socket
// is destroyed only after that thread sees Enable == 0. An immediate same-frame restart can
// write both CVars within microseconds, before the worker observes the disable, leaving the old
// Socket bound. Delay the restart long enough for the worker to release it (idle polling is 0.5s).
	const bool bEnableClient = (ClientPort > 0);
	if (FTsRep::Cache().bIsNetProfileEnabled)
	{
		DisableNetProfile();

		FTimerManager& TimerManager = GetWorldTimerManager();
		FTimerHandle RestartTimerHandle;
		TimerManager.SetTimer(
			RestartTimerHandle,
			FTimerDelegate::CreateWeakLambda(this, [this, ServerPort, ClientPort, bEnableClient, StreamMask]()
			{
				SetNetProfilePort(ServerPort, ClientPort);
				SetNetProfileStreamMask(StreamMask);
				SetNetProfileCVars(true, bEnableClient);
				FTsRep::Cache().bIsNetProfileEnabled = true;
			}),
			0.6f,   // 须大于工作线程空闲轮询间隔（0.5s），确保旧监听 Socket 已销毁
			false);
		return;
	}

	SetNetProfilePort(ServerPort, ClientPort);
	SetNetProfileStreamMask(StreamMask);
	SetNetProfileCVars(true, bEnableClient);
	FTsRep::Cache().bIsNetProfileEnabled = true;
}

void ATsPlayerControllerBase::DisableNetProfile()
{
// Always include the client CVar when disabling (bIncludeClientCapture=true), so receiver
// capture is closed even if it was enabled earlier. If it was never enabled, setting 0 to 0 is harmless.
	SetNetProfileCVars(false, true);
	FTsRep::Cache().bIsNetProfileEnabled = false;
}
