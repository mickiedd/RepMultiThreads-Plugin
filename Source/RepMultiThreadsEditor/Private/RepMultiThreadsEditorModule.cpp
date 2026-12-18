// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "RepMultiThreadsEditorModule.h"
#include "RepMultiThreadsSetup.h"

#include "Framework/Commands/UIAction.h"
#include "HAL/IConsoleManager.h"
#include "Misc/MessageDialog.h"
#include "Styling/AppStyle.h"
#include "ToolMenus.h"

#define LOCTEXT_NAMESPACE "RepMultiThreadsEditor"

DEFINE_LOG_CATEGORY_STATIC(LogRepMultiThreadsEditor, Log, All);

FRepMultiThreadsEditorModule::FRepMultiThreadsEditorModule() = default;
FRepMultiThreadsEditorModule::~FRepMultiThreadsEditorModule() = default;

void FRepMultiThreadsEditorModule::StartupModule()
{
	ValidateCommand = MakeUnique<FAutoConsoleCommand>(
		TEXT("RepMultiThreads.ValidateSetup"),
		TEXT("Check the saved RepMultiThreads configuration and print the findings to the Output Log."),
		FConsoleCommandDelegate::CreateStatic(&Validate, false));
	UToolMenus::RegisterStartupCallback(
		FSimpleMulticastDelegate::FDelegate::CreateRaw(this, &FRepMultiThreadsEditorModule::RegisterMenus));
}

void FRepMultiThreadsEditorModule::ShutdownModule()
{
	UToolMenus::UnRegisterStartupCallback(this);
	UToolMenus::UnregisterOwner(this);
	ValidateCommand.Reset();
}

void FRepMultiThreadsEditorModule::Validate(bool bShowDialog)
{
	const FText Report = RepMultiThreads::Setup::ReadProject().ToText();
	UE_LOG(LogRepMultiThreadsEditor, Display, TEXT("%s"), *Report.ToString());
	if (bShowDialog)
	{
		FMessageDialog::Open(EAppMsgType::Ok, Report, LOCTEXT("ReportTitle", "RepMultiThreads Setup"));
	}
}

void FRepMultiThreadsEditorModule::RegisterMenus()
{
	FToolMenuOwnerScoped Owner(this);
	UToolMenu* Tools = UToolMenus::Get()->ExtendMenu("LevelEditor.MainMenu.Tools");
	Tools->FindOrAddSection("RepMultiThreads").AddMenuEntry(
		"RepMultiThreads.ValidateSetup",
		LOCTEXT("ValidateSetup", "Validate RepMultiThreads Setup"),
		LOCTEXT("ValidateTip", "Check the project's saved driver, connection, game instance, Iris and UDP port defaults. Leaves settings unchanged."),
		FSlateIcon(FAppStyle::GetAppStyleSetName(), "Icons.Settings"),
		FUIAction(FExecuteAction::CreateStatic(&Validate, true)));
}

IMPLEMENT_MODULE(FRepMultiThreadsEditorModule, RepMultiThreadsEditor)

#undef LOCTEXT_NAMESPACE
