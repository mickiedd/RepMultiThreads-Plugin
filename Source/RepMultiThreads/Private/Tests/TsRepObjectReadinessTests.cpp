// Copyright 2026 Mickie Zhou. All Rights Reserved.

// Regression coverage for obj-specific retry readiness. A resolved UObject is not sufficient:
// payload application must remain pending until the actor/component has entered BeginPlay.

#include "Misc/AutomationTest.h"
#include "Engine/World.h"
#include "Components/SceneComponent.h"
#include "TsRepClientObjectReadiness.h"

#if WITH_DEV_AUTOMATION_TESTS

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepObjectReadiness_WaitsForBeginPlay,
	"RepMultiThreads.ObjectData.RetryWaitsForBeginPlay",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepObjectReadiness_WaitsForBeginPlay::RunTest(const FString&)
{
	TestFalse(TEXT("Null object is not ready"),
		TsRepClientObjectReadiness::IsReadyForApply(nullptr));

	// Only an actor's BeginPlay state is required. Avoid initializing game subsystems.
	UWorld* TestWorld = UWorld::CreateWorld(EWorldType::None, false, TEXT("TsRepObjectReadinessTestWorld"));
	TestNotNull(TEXT("Transient test world was created"), TestWorld);
	if (!TestWorld)
	{
		return false;
	}
	TestFalse(TEXT("Readiness fixture must not initialize a gameplay world"), TestWorld->IsGameWorld());
	AActor* Actor = TestWorld->SpawnActor<AActor>();
	TestNotNull(TEXT("Test actor was spawned"), Actor);
	if (Actor)
	{
		TestFalse(TEXT("Resolved actor remains pending before BeginPlay"),
			TsRepClientObjectReadiness::IsReadyForApply(Actor));

		Actor->DispatchBeginPlay();
		TestTrue(TEXT("Actor becomes ready after BeginPlay"),
			TsRepClientObjectReadiness::IsReadyForApply(Actor));
	}

	TestWorld->DestroyWorld(false);
	return Actor != nullptr;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(
	FTsRepObjectReadiness_RetryRequiresSchemaRegistration,
	"RepMultiThreads.ObjectData.RetryRequiresLifecycleAndSchema",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)

bool FTsRepObjectReadiness_RetryRequiresSchemaRegistration::RunTest(const FString&)
{
	TestFalse(TEXT("A null object is never eligible for object-data retry"),
		TsRepClientObjectReadiness::IsReadyForObjSpecificRetry(nullptr, true));

	UWorld* TestWorld = UWorld::CreateWorld(EWorldType::None, false, TEXT("TsRepObjectRetryGateTestWorld"));
	TestNotNull(TEXT("Transient retry-gate world was created"), TestWorld);
	if (!TestWorld)
	{
		return false;
	}

	AActor* Actor = TestWorld->SpawnActor<AActor>();
	TestNotNull(TEXT("Retry-gate actor was spawned"), Actor);
	if (Actor)
	{
		// Use a concrete component: allocating abstract UActorComponent ensures in editor
		// and crashes a standalone automation host before the readiness assertions run.
		UActorComponent* Component = NewObject<USceneComponent>(Actor);
		TestNotNull(TEXT("Retry-gate component was created"), Component);
		if (Component)
		{
			Actor->AddInstanceComponent(Component);
			Component->RegisterComponent();
			TestFalse(TEXT("Resolved component remains pending before BeginPlay"),
				TsRepClientObjectReadiness::IsReadyForObjSpecificRetry(Component, true));
		}

		TestFalse(TEXT("Resolved but not begun actor stays out of retry"),
			TsRepClientObjectReadiness::IsReadyForObjSpecificRetry(Actor, true));

		Actor->DispatchBeginPlay();
		TestTrue(TEXT("Begun actor with registered schema is retry-ready"),
			TsRepClientObjectReadiness::IsReadyForObjSpecificRetry(Actor, true));
		if (Component)
		{
			TestTrue(TEXT("Begun component with registered schema is retry-ready"),
				TsRepClientObjectReadiness::IsReadyForObjSpecificRetry(Component, true));
		}
		TestFalse(TEXT("Begun actor without registered schema stays out of retry"),
			TsRepClientObjectReadiness::IsReadyForObjSpecificRetry(Actor, false));
	}

	TestWorld->DestroyWorld(false);
	return Actor != nullptr;
}

#endif // WITH_DEV_AUTOMATION_TESTS
