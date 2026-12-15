// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "RepMultiThreadsSetup.h"

#include "AssetRegistry/IAssetRegistry.h"
#include "Engine/Engine.h"
#include "Engine/GameEngine.h"
#include "GameNetConnection.h"
#include "GameNetDriver.h"
#include "Misc/ConfigCacheIni.h"
#include "Misc/ConfigUtilities.h"
#include "Misc/StringOutputDevice.h"
#include "Net/Core/Connection/NetEnums.h"
#include "TsGameInstanceBase.h"
#include "TsRepRouter.h"
#include "UObject/SoftObjectPath.h"

#define LOCTEXT_NAMESPACE "RepMultiThreadsSetup"

namespace RepMultiThreads::Setup
{
namespace
{
	const FName GameDriverName(TEXT("GameNetDriver"));

	// Use the saved GameEngine chain, not the running editor engine's CDO.
	// GetArray also returns true for an explicit !Key=ClearArray.
	template<typename T>
	TArray<T> ReadDriverSettings(const FConfigFile& Ini, const UClass* EngineClass, const TCHAR* Key, FReport& Report)
	{
		TArray<FString> Values;
		for (const UClass* Class = EngineClass; Class; Class = Class->GetSuperClass())
		{
			if (Ini.GetArray(*Class->GetPathName(), Key, Values)) break;
		}
		TArray<T> Result;
		for (const FString& Value : Values)
		{
			T Entry;
			FStringOutputDevice Diagnostics;
			UScriptStruct* Type = T::StaticStruct();
			if (!Type->ImportText(*Value, &Entry, nullptr, PPF_None, &Diagnostics, Type->GetName()) || !Diagnostics.IsEmpty())
			{
				Report.Errors.Add(FText::Format(LOCTEXT("Malformed", "Check the syntax of {0} entry {1} in the Engine configuration."),
					FText::FromString(Key), FText::AsNumber(Result.Num() + 1)));
				break;
			}
			Result.Add(MoveTemp(Entry));
		}
		return Result;
	}

	// Do not load a Blueprint or run project code just to check inheritance.
	bool IsCompatible(const FString& Path, const UClass* Base)
	{
		if (!Path.StartsWith(TEXT("/")) || !Path.Contains(TEXT("."))) return false;
		const FSoftClassPath Reference(Path);
		if (const UClass* Class = Reference.ResolveClass())
		{
			return Class->IsChildOf(Base) && !Class->HasAnyClassFlags(CLASS_Abstract);
		}
		IAssetRegistry* Registry = IAssetRegistry::Get();
		TArray<FTopLevelAssetPath> Parents;
		return Registry && Registry->GetAncestorClassNames(Reference.GetAssetPath(), Parents)
			&& Parents.Contains(Base->GetClassPathName());
	}

	void CheckDrivers(const FConfigFile& Ini, const UClass* EngineClass, FReport& Report)
	{
		const TArray<FNetDriverDefinition> Drivers = ReadDriverSettings<FNetDriverDefinition>(
			Ini, EngineClass, TEXT("NetDriverDefinitions"), Report);
		const FNetDriverDefinition* GameDriver = nullptr;
		for (const FNetDriverDefinition& Driver : Drivers)
		{
			if (Driver.DefName != GameDriverName) continue;
			if (GameDriver)
			{
				Report.Errors.Add(LOCTEXT("Duplicate", "Multiple GameNetDriver definitions found. Unreal selects the first. Keep one and preserve any other named drivers."));
				break;
			}
			GameDriver = &Driver;
		}
		const UClass* Base = UGameNetDriver::StaticClass();
		const FString DriverPath = GameDriver ? GameDriver->DriverClassName.ToString() : TEXT("None");
		if (!IsCompatible(DriverPath, Base))
		{
			Report.Errors.Add(FText::Format(LOCTEXT("Driver", "GameNetDriver is {0}. Set DriverClassName and DriverClassNameFallback to {1} in NetDriverDefinitions under [/Script/Engine.GameEngine]."),
				FText::FromString(DriverPath), FText::FromString(Base->GetPathName())));
			return;
		}
		if (!IsCompatible(GameDriver->DriverClassNameFallback.ToString(), Base))
		{
			Report.Warnings.Add(FText::Format(LOCTEXT("Fallback", "Set DriverClassNameFallback to {0} so fallback cannot silently bypass worker replication."), FText::FromString(DriverPath)));
		}
		FString Connection;
		const UClass* DriverClass = FSoftClassPath(DriverPath).ResolveClass();
		for (const UClass* Class = DriverClass ? DriverClass : Base; Class; Class = Class->GetSuperClass())
		{
			if (Ini.GetString(*Class->GetPathName(), TEXT("NetConnectionClassName"), Connection)) break;
		}
		const UClass* Required = UGameNetConnection::StaticClass();
		// UGameNetDriver::InitBase upgrades the inherited stock IP default.
		if (Connection.IsEmpty() || Connection == TEXT("/Script/OnlineSubsystemUtils.IpConnection"))
		{
			Connection = Required->GetPathName();
		}
		if (!IsCompatible(Connection, Required))
		{
			Report.Errors.Add(FText::Format(LOCTEXT("Connection", "Cannot verify connection {0}. Set NetConnectionClassName={1} under [{2}]."),
				FText::FromString(Connection), FText::FromString(Required->GetPathName()), FText::FromString(DriverPath)));
		}
		Report.Details.Add(FText::Format(LOCTEXT("Drivers", "Driver  {0}\nConnection  {1}"), FText::FromString(DriverPath), FText::FromString(Connection)));
	}

	void CheckIris(const FConfigFile& Ini, const UClass* EngineClass, FReport& Report)
	{
		const TArray<FIrisNetDriverConfig> Configs = ReadDriverSettings<FIrisNetDriverConfig>(
			Ini, EngineClass, TEXT("IrisNetDriverConfigs"), Report);
		// Match UEngine::GetIrisNetDriverConfig precedence for GameNetDriver.
		const FIrisNetDriverConfig* Config = Configs.FindByPredicate([](const FIrisNetDriverConfig& C) { return C.NetDriverName == GameDriverName; });
		if (!Config)
		{
			Config = Configs.FindByPredicate([](const FIrisNetDriverConfig& C)
			{
				return !C.NetDriverWildcardName.IsEmpty() && GameDriverName.ToString().MatchesWildcard(C.NetDriverWildcardName);
			});
		}
		if (!Config)
		{
			Config = Configs.FindByPredicate([](const FIrisNetDriverConfig& C) { return C.NetDriverDefinition == GameDriverName; });
		}
		// UE applies the Engine [ConsoleVariables] section after [SystemSettings].
		FString Value;
		const TCHAR* Key = TEXT("net.Iris.UseIrisReplication");
		if (!Ini.GetString(TEXT("ConsoleVariables"), Key, Value))
		{
			Ini.GetString(TEXT("SystemSettings"), Key, Value);
		}
		const int32 UseIris = FCString::Atoi(UE::ConfigUtilities::ConvertValueFromHumanFriendlyValue(*Value));
		if (Config && Config->bCanUseIris && (Config->PreferredReplicationSystem == EReplicationSystem::Iris ||
			(Config->PreferredReplicationSystem == EReplicationSystem::Default && UseIris > 0)))
		{
			Report.Errors.Add(LOCTEXT("Iris", "GameNetDriver defaults to Iris. Set bCanUseIris=false in its IrisNetDriverConfigs entry or select PreferredReplicationSystem=Generic. RepMultiThreads needs actor channels."));
		}
		else
		{
			Report.Details.Add(LOCTEXT("Generic", "Replication default  Generic actor channels"));
		}
	}

	void CheckPorts(const FConfigFile& Ini, FReport& Report)
	{
		// The router override is launch-only. Calling GetTsRepRouterPort here
		// would cache the editor process's command line instead of the default.
		constexpr int32 DefaultRouterPort = 9527;
		constexpr int32 MaxPrimary = MAX_uint16 - TS_REP_SERVER_PORT_DELTA;
		FString Value;
		if (!Ini.GetString(TEXT("URL"), TEXT("Port"), Value)) Value = TEXT("7777");
		uint16 Primary = 0;
		if (!TryParseTsRepRouterPort(Value, Primary) || Primary > MaxPrimary)
		{
			Report.Errors.Add(FText::Format(LOCTEXT("Port", "Set Port in [URL] to an integer from 1 to {0}. The worker port must fit in the UDP port range."),
				FText::FromString(FString::FromInt(MaxPrimary))));
			return;
		}
		const int32 Worker = Primary + TS_REP_SERVER_PORT_DELTA;
		if (Primary == DefaultRouterPort || Worker == DefaultRouterPort)
		{
			Report.Errors.Add(LOCTEXT("Collision", "The router shares a port with another endpoint. Change Port in [URL] or launch the server with a distinct -TsRepRouterPort=<port>."));
		}
		Report.Details.Add(FText::Format(LOCTEXT("Ports", "UDP defaults  Game {0}, worker {1}, router {2}"),
			FText::FromString(FString::FromInt(Primary)), FText::FromString(FString::FromInt(Worker)), FText::FromString(FString::FromInt(DefaultRouterPort))));
	}
}

FReport Inspect(const FConfigFile& EngineIni)
{
	FReport Report;
	FString EnginePath;
	EngineIni.GetString(TEXT("/Script/Engine.Engine"), TEXT("GameEngine"), EnginePath);
	const UClass* EngineClass = EnginePath.StartsWith(TEXT("/")) ? FSoftClassPath(EnginePath).ResolveClass() : nullptr;
	if (!EngineClass || !EngineClass->IsChildOf(UGameEngine::StaticClass()))
	{
		if (!EnginePath.IsEmpty()) Report.Warnings.Add(LOCTEXT("Engine", "Could not resolve GameEngine. Verify any custom engine section separately."));
		EngineClass = UGameEngine::StaticClass();
	}
	CheckDrivers(EngineIni, EngineClass, Report);
	CheckIris(EngineIni, EngineClass, Report);
	FString Instance;
	EngineIni.GetString(TEXT("/Script/EngineSettings.GameMapsSettings"), TEXT("GameInstanceClass"), Instance);
	if (!IsCompatible(Instance, UTsGameInstanceBase::StaticClass()))
	{
		Report.Warnings.Add(LOCTEXT("Instance", "Check Game Instance Class in Project Settings > Maps & Modes. Use TsGameInstanceBase or a subclass for global and private variables and world changes."));
	}
	Report.Details.Add(FText::Format(LOCTEXT("InstanceValue", "Game instance  {0}"), FText::FromString(Instance.IsEmpty() ? FString(TEXT("Default")) : Instance)));
	CheckPorts(EngineIni, Report);
	return Report;
}

FReport ReadProject()
{
	FConfigFile EngineIni;
	if (FConfigCacheIni::LoadLocalIniFile(EngineIni, TEXT("Engine"), true, nullptr, true))
	{
		return Inspect(EngineIni);
	}
	FReport Report;
	Report.Errors.Add(LOCTEXT("Missing", "Could not read the Engine configuration. Check Config/DefaultEngine.ini and the platform configuration files."));
	return Report;
}

FText FReport::ToText() const
{
	TArray<FText> Lines;
	Lines.Add(Errors.IsEmpty() && Warnings.IsEmpty() ? LOCTEXT("Pass", "RepMultiThreads setup checks passed.") :
		FText::Format(LOCTEXT("Issues", "RepMultiThreads setup found {0} errors and {1} warnings."), FText::AsNumber(Errors.Num()), FText::AsNumber(Warnings.Num())));
	for (const FText& Error : Errors) Lines.Add(FText::Format(LOCTEXT("Error", "Error — {0}"), Error));
	for (const FText& Warning : Warnings) Lines.Add(FText::Format(LOCTEXT("Warning", "Warning — {0}"), Warning));
	Lines.Add(FText::GetEmpty());
	Lines.Append(Details);
	Lines.Add(LOCTEXT("Scope", "\nChecked the Engine configuration for this platform. Server launch overrides and port availability can differ. Test with a dedicated server and separate client processes."));
	return FText::Join(FText::FromString(TEXT("\n")), Lines);
}
}

#undef LOCTEXT_NAMESPACE
