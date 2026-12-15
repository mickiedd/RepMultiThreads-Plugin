// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "GameDemoNetDriver.h"

#include "HAL/FileManager.h"
#include "Misc/Paths.h"
#include "TsRep.h"
#include "TsRepThread.h"

bool UGameDemoNetDriver::InitConnect(FNetworkNotify* InNotify, const FURL& ConnectURL, FString& Error)
{
	if (!Super::InitConnect(InNotify, ConnectURL, Error))
	{
		return false;
	}
	if (IsRunningDedicatedServer())
	{
		return true;
	}

	// Prefer the recording with the same name. Older recordings use a separate timestamp.
	IFileManager& FileManager = IFileManager::Get();
	const FString DemosDirectory = FPaths::ProjectSavedDir() / TEXT("Demos");
	TArray<FString> Files;
	FileManager.FindFiles(Files, *DemosDirectory, TEXT("tsrepreplay"));
	FString Selected;
	FDateTime Latest = FDateTime::MinValue();
	for (const FString& File : Files)
	{
		const FString Path = DemosDirectory / File;
		const FFileStatData Stat = FileManager.GetStatData(*Path);
		if (Stat.FileSize <= 1024) continue;
		const bool bMatchingName = FPaths::GetBaseFilename(File) == FPaths::GetBaseFilename(ConnectURL.Map);
		if (bMatchingName || Stat.CreationTime > Latest)
		{
			Latest = Stat.CreationTime;
			Selected = Path;
			if (bMatchingName) break;
		}
	}
	if (!Selected.IsEmpty() && FTsRep::Thread().Init(ERepFun_Main))
	{
		FTsRep::Cache().NetDriver = this;
		FTsRep::Thread()[ERepFun_Main]->RequestPlayDemoRecord(Selected);
		FTsRepRunnable::DriverTickRate.Store(30);
	}
	return true;
}

void UGameDemoNetDriver::BeginDestroy()
{
	if (FTsRep::Cache().NetDriver == this)
	{
		FTsRepRunnable::DriverTickRate.Store(0);
		FTsRep::Cache().NetDriver = nullptr;
		FTsRep::Stop();
	}
	Super::BeginDestroy();
}

// UE 5.8 reads playback packets through a nonvirtual function. Sample its replay clock
// from the public dispatch hook after the engine has processed the current frame.
void UGameDemoNetDriver::TickDispatch(float DeltaSeconds)
{
	Super::TickDispatch(DeltaSeconds);
	if (IsPlaying() && FTsRep::Cache().NetDriver == this && FTsRep::IsValid())
	{
		FTsRep::Thread()[ERepFun_Main]->RequestUpdateFrameTime(GetDemoCurrentTime());
	}
}

UObject* UGameDemoNetDriver::GetObject(const uint64 InNetGUIDValue) const
{
	for (FTsRepObjectIterator It; It; ++It)
	{
		if (const auto NetObj = *It;
			ensure(NetObj) && NetObj->GetReplayNetGUID() == InNetGUIDValue)
		{
			return Cast<UObject>(NetObj);
		}
	}
	return nullptr;
}

void UGameDemoNetDriver::TickFlush(const float DeltaSeconds)
{
	if (FTsRep::Cache().NetDriver == this)
	{
		FTsRep::Task().Tick();
	}
	Super::TickFlush(DeltaSeconds);
}
