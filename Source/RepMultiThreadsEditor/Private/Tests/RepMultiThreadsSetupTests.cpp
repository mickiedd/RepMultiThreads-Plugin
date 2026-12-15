// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "RepMultiThreadsSetup.h"

#if WITH_DEV_AUTOMATION_TESTS
#include "Misc/AutomationTest.h"
#include "Misc/ConfigCacheIni.h"

namespace RepMultiThreads::Setup
{
namespace
{
	void MakeProject(FConfigFile& Ini)
	{
		Ini.CombineFromBuffer(
			TEXT("[/Script/Engine.Engine]\n")
			TEXT("+NetDriverDefinitions=(DefName=GameNetDriver,DriverClassName=\"/Script/OnlineSubsystemUtils.IpNetDriver\")\n")
			TEXT("+IrisNetDriverConfigs=(NetDriverDefinition=GameNetDriver,bCanUseIris=true)\n")
			TEXT("[/Script/Engine.GameEngine]\n")
			TEXT("!NetDriverDefinitions=ClearArray\n")
			TEXT("+NetDriverDefinitions=(DefName=BeaconNetDriver,DriverClassName=\"/Script/OnlineSubsystemUtils.IpNetDriver\")\n")
			TEXT("+NetDriverDefinitions=(DefName=\"GameNetDriver\",DriverClassName=\"/Script/RepMultiThreads.GameNetDriver\",DriverClassNameFallback=\"/Script/RepMultiThreads.GameNetDriver\")\n")
			TEXT("[/Script/OnlineSubsystemUtils.IpNetDriver]\n")
			TEXT("NetConnectionClassName=/Script/OnlineSubsystemUtils.IpConnection\n")
			TEXT("[/Script/EngineSettings.GameMapsSettings]\n")
			TEXT("GameInstanceClass=/Script/RepMultiThreads.TsGameInstanceBase\n")
			TEXT("[SystemSettings]\n")
			TEXT("net.Iris.UseIrisReplication=0\n"), TEXT("DefaultEngine.ini"));
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSetupDriverTest, "RepMultiThreads.Editor.Setup.Drivers",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSetupDriverTest::RunTest(const FString&)
{
	FConfigFile Ini;
	MakeProject(Ini);
	const FReport Initial = Inspect(Ini);
	TestTrue(TEXT("A GameEngine override replaces the stock driver"), Initial.Errors.IsEmpty());
	TestTrue(TEXT("A stock IP connection is upgraded automatically"), Initial.Warnings.IsEmpty());
	TestTrue(TEXT("Show the effective connection class"), Initial.ToText().ToString().Contains(TEXT("/Script/RepMultiThreads.GameNetConnection")));

	Ini.SetString(TEXT("/Script/RepMultiThreads.GameNetDriver"), TEXT("NetConnectionClassName"), TEXT("/Script/Engine.NetConnection"));
	TestEqual(TEXT("Unrelated connection class fails validation"), Inspect(Ini).Errors.Num(), 1);
	Ini.SetString(TEXT("/Script/RepMultiThreads.GameNetDriver"), TEXT("NetConnectionClassName"), TEXT("/Script/RepMultiThreads.GameNetConnection"));
	Ini.SetString(TEXT("/Script/EngineSettings.GameMapsSettings"), TEXT("GameInstanceClass"), TEXT("/Script/Engine.GameInstance"));
	TestEqual(TEXT("Missing game instance integration is actionable"), Inspect(Ini).Warnings.Num(), 1);
	Ini.CombineFromBuffer(TEXT("[/Script/Engine.GameEngine]\n+NetDriverDefinitions=(DefName=GameNetDriver,DriverClassName=\"/Script/OnlineSubsystemUtils.IpNetDriver\")\n"), TEXT("DefaultEngine.ini"));
	TestEqual(TEXT("A duplicate primary driver cannot silently shadow another"), Inspect(Ini).Errors.Num(), 1);
	Ini.CombineFromBuffer(TEXT("[/Script/Engine.GameEngine]\n!NetDriverDefinitions=ClearArray\n"), TEXT("DefaultEngine.ini"));
	TestEqual(TEXT("A missing driver is detected"), Inspect(Ini).Errors.Num(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSetupIrisTest, "RepMultiThreads.Editor.Setup.Iris",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSetupIrisTest::RunTest(const FString&)
{
	FConfigFile Ini;
	MakeProject(Ini);
	Ini.SetString(TEXT("SystemSettings"), TEXT("net.Iris.UseIrisReplication"), TEXT("1"));
	TestEqual(TEXT("Enabled Iris on an eligible driver is rejected"), Inspect(Ini).Errors.Num(), 1);
	Ini.SetString(TEXT("ConsoleVariables"), TEXT("net.Iris.UseIrisReplication"), TEXT("Off"));
	TestTrue(TEXT("ConsoleVariables can override SystemSettings"), Inspect(Ini).Errors.IsEmpty());
	Ini.SetString(TEXT("ConsoleVariables"), TEXT("net.Iris.UseIrisReplication"), TEXT("On"));
	TestEqual(TEXT("Human-readable console variable values are supported"), Inspect(Ini).Errors.Num(), 1);
	Ini.CombineFromBuffer(TEXT("[/Script/Engine.Engine]\n+IrisNetDriverConfigs=(NetDriverWildcardName=\"Game*\",bCanUseIris=false)\n"), TEXT("DefaultEngine.ini"));
	TestTrue(TEXT("Wildcard restrictions override definition defaults"), Inspect(Ini).Errors.IsEmpty());
	Ini.SetString(TEXT("ConsoleVariables"), TEXT("net.Iris.UseIrisReplication"), TEXT("0"));
	Ini.CombineFromBuffer(TEXT("[/Script/Engine.Engine]\n+IrisNetDriverConfigs=(NetDriverName=GameNetDriver,bCanUseIris=true,PreferredReplicationSystem=Iris)\n"), TEXT("DefaultEngine.ini"));
	TestEqual(TEXT("An exact name can prefer Iris over the global setting"), Inspect(Ini).Errors.Num(), 1);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FSetupPortTest, "RepMultiThreads.Editor.Setup.Ports",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::ProductFilter)

bool FSetupPortTest::RunTest(const FString&)
{
	FConfigFile Ini;
	MakeProject(Ini);
	for (const TCHAR* Invalid : { TEXT("0"), TEXT("9527"), TEXT("55536"), TEXT("7777x"), TEXT("65536") })
	{
		Ini.SetString(TEXT("URL"), TEXT("Port"), Invalid);
		TestEqual(FString::Printf(TEXT("Reject invalid or conflicting port %s"), Invalid), Inspect(Ini).Errors.Num(), 1);
	}
	Ini.SetString(TEXT("URL"), TEXT("Port"), TEXT("55535"));
	const FReport Result = Inspect(Ini);
	TestTrue(TEXT("Largest valid primary port"), Result.Errors.IsEmpty());
	TestTrue(TEXT("Show actual worker port"), Result.ToText().ToString().Contains(TEXT("65535")));
	return true;
}
}
#endif
