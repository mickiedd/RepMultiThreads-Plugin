// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Modules/ModuleManager.h"
#include "Templates/UniquePtr.h"

class FAutoConsoleCommand;

class FRepMultiThreadsEditorModule final : public IModuleInterface
{
public:
	FRepMultiThreadsEditorModule();
	virtual ~FRepMultiThreadsEditorModule() override;

	virtual void StartupModule() override;
	virtual void ShutdownModule() override;

private:
	static void Validate(bool bShowDialog);
	void RegisterMenus();

	TUniquePtr<FAutoConsoleCommand> ValidateCommand;
};
