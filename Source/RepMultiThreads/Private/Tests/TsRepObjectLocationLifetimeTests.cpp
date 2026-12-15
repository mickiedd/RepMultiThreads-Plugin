// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRep.h"
#include "UObject/Package.h"
#include "TsRepNetGUID.h"
#include "Async/Async.h"
#include "HAL/Event.h"
#include "Misc/AutomationTest.h"

#if WITH_DEV_AUTOMATION_TESTS
IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepGuidRefreshTest,
	"RepMultiThreads.ObjectLocationLifetime.RefreshAndMoveGuid",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepGuidRefreshTest::RunTest(const FString&)
{
	FTsRepNetGUID Cache;
	UObject* Object = GetTransientPackage();
	UObject* Replacement = UObject::StaticClass();
	const FNetworkGUID Local = FNetworkGUID::CreateFromIndex(10, false);
	const FNetworkGUID Remote = FNetworkGUID::CreateFromIndex(11, false);
	Cache.CacheNetGUID(0, Local, Object);
	Cache.SaveLocation(0, Local, FVector(12, 34, 56));
	Cache.CacheNetGUID(0, Local, Object);
	TestTrue(TEXT("Stable refresh preserves metadata"), Cache.GetLocation(0, Local) == FVector(12, 34, 56));
	Cache.CacheNetGUID(7777, Remote, Object);
	TestNull(TEXT("Previous mapping retired"), Cache.GetObjectFromNetGUID(0, Local));
	TestTrue(TEXT("New mapping resolves"), Cache.GetObjectFromNetGUID(7777, Remote) == Object);
	Cache.CacheNetGUID(7777, Remote, Replacement);
	TestTrue(TEXT("Reused GUID resolves replacement"), Cache.GetObjectFromNetGUID(7777, Remote) == Replacement);
	Cache.CacheNetGUID(7777, Remote, nullptr);
	TestNull(TEXT("Null clears the mapping"), Cache.GetObjectFromNetGUID(7777, Remote));
	return true;
}

namespace
{
	constexpr OBJECT_UNIQUE_TYPE TestActor = 0xF1000101u;
	constexpr OBJECT_UNIQUE_TYPE TestComponent = 0xF1000102u;
	const FVector_NetQuantize OldLocation(10, 20, 30);
	const FVector_NetQuantize NewLocation(40, 50, 60);

	struct FScopedLocationObjects
	{
		FTsRepCache& Cache = FTsRep::Cache();
		FScopedLocationObjects()
		{
			Cache.RegisterObjectLocationLifetime(TestActor);
			Cache.RegisterObjectLocationLifetime(TestComponent);
		}
		~FScopedLocationObjects()
		{
			Cache.RetireObjectLocationLifetime(TestActor);
			Cache.RetireObjectLocationLifetime(TestComponent);
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepLocationQueuedTeardown,
	"RepMultiThreads.ObjectLocationLifetime.QueuedMovementAfterTeardown",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepLocationQueuedTeardown::RunTest(const FString&)
{
	FScopedLocationObjects Objects;
	FTsRepCache& Cache = Objects.Cache;
	const uint8 Payload = 1;
	// Use the production queue record constructor: the token must be captured before teardown,
	// not looked up later when the worker eventually drains the movement.
	FServerRawData Queued(EServerRawDataType::DataType_ObjSpecify, TestActor,
		&Payload, sizeof(Payload), TEXT("ReplicatedMovement"), NS_FRepMovement);
	const TSet<OBJECT_UNIQUE_TYPE> Components{ TestComponent };
	TestTrue(TEXT("Live actor movement is accepted"),
		Cache.TrySaveObjectLocation(TestActor, Queued.LocationLifetime, OldLocation, Components));
	TestTrue(TEXT("Live component receives parent movement"), Cache.ObjLocationList.Contains(TestComponent));
	Cache.RetireObjectLocationLifetime(TestActor);
	Cache.RetireObjectLocationLifetime(TestComponent);
	TestFalse(TEXT("Queued movement cannot restore retired locations"),
		Cache.TrySaveObjectLocation(TestActor, Queued.LocationLifetime, OldLocation, Components));
	TestFalse(TEXT("Actor location stays removed"), Cache.ObjLocationList.Contains(TestActor));
	TestFalse(TEXT("Component location stays removed"), Cache.ObjLocationList.Contains(TestComponent));
	TestEqual(TEXT("Retirement releases the active registration"),
		Cache.CaptureObjectLocationLifetime(TestActor).Generation, uint64(0));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepLocationReplacement,
	"RepMultiThreads.ObjectLocationLifetime.ReusedIdRejectsOldMovement",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepLocationReplacement::RunTest(const FString&)
{
	FScopedLocationObjects Objects;
	FTsRepCache& Cache = Objects.Cache;
	const uint8 Payload = 1;
	FServerRawData Old(EServerRawDataType::DataType_ObjSpecify, TestActor,
		&Payload, sizeof(Payload), TEXT("ReplicatedMovement"), NS_FRepMovement);
	Cache.RetireObjectLocationLifetime(TestActor);
	Cache.RegisterObjectLocationLifetime(TestActor);
	FServerRawData Fresh(EServerRawDataType::DataType_ObjSpecify, TestActor,
		&Payload, sizeof(Payload), TEXT("ReplicatedMovement"), NS_FRepMovement);
	TestTrue(TEXT("Replacement gets a later generation"),
		Fresh.LocationLifetime.Generation > Old.LocationLifetime.Generation);
	TestTrue(TEXT("Fresh replacement movement works"),
		Cache.TrySaveObjectLocation(TestActor, Fresh.LocationLifetime, NewLocation));
	Cache.RemoveRetiredObjectLocation(TestActor);
	TestFalse(TEXT("Old queued movement cannot overwrite the replacement"),
		Cache.TrySaveObjectLocation(TestActor, Old.LocationLifetime, OldLocation));
	FVector_NetQuantize Actual(FVector::ZeroVector);
	TestTrue(TEXT("Delayed removal preserves live replacement location"), Cache.ObjLocationList.Find(TestActor, Actual));
	TestTrue(TEXT("Replacement location is unchanged"), Actual.Equals(NewLocation));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepLocationComponentTeardown,
	"RepMultiThreads.ObjectLocationLifetime.ComponentTeardownWithLiveParent",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepLocationComponentTeardown::RunTest(const FString&)
{
	FScopedLocationObjects Objects;
	FTsRepCache& Cache = Objects.Cache;
	const auto Queued = Cache.CaptureObjectLocationLifetime(TestActor);
	const TSet<OBJECT_UNIQUE_TYPE> StaleWorkerChildren{ TestComponent };
	Cache.RetireObjectLocationLifetime(TestComponent);
	TestTrue(TEXT("Parent can continue moving after component teardown"),
		Cache.TrySaveObjectLocation(TestActor, Queued, OldLocation, StaleWorkerChildren));
	TestFalse(TEXT("Stale worker child index cannot revive component"), Cache.ObjLocationList.Contains(TestComponent));
	Cache.RegisterObjectLocationLifetime(TestComponent);
	Cache.TrySaveObjectLocation(TestComponent, Cache.CaptureObjectLocationLifetime(TestComponent), NewLocation);
	Cache.TrySaveObjectLocation(TestActor, Queued, OldLocation, StaleWorkerChildren);
	FVector_NetQuantize Actual(FVector::ZeroVector);
	Cache.ObjLocationList.Find(TestComponent, Actual);
	TestTrue(TEXT("Pre-replacement parent movement cannot overwrite new component"), Actual.Equals(NewLocation));
	Cache.TrySaveObjectLocation(TestActor, Cache.CaptureObjectLocationLifetime(TestActor), OldLocation, StaleWorkerChildren);
	Cache.ObjLocationList.Find(TestComponent, Actual);
	TestTrue(TEXT("Newly queued parent movement reaches current component"), Actual.Equals(OldLocation));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepLocationConcurrentTeardown,
	"RepMultiThreads.ObjectLocationLifetime.ConcurrentMovementAndTeardown",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepLocationConcurrentTeardown::RunTest(const FString&)
{
	FScopedLocationObjects Objects;
	FTsRepCache& Cache = Objects.Cache;
	FEvent* Started = FPlatformProcess::GetSynchEventFromPool(true);
	const auto Queued = Cache.CaptureObjectLocationLifetime(TestActor);
	auto Worker = Async(EAsyncExecution::Thread, [&Cache, Queued, Started]()
	{
		Started->Trigger();
		for (int32 i = 0; i < 4096; ++i)
		{
			Cache.TrySaveObjectLocation(TestActor, Queued, OldLocation, { TestComponent });
		}
	});
	Started->Wait();
	Cache.RetireObjectLocationLifetime(TestActor);
	Cache.RetireObjectLocationLifetime(TestComponent);
	Worker.Wait();
	FPlatformProcess::ReturnSynchEventToPool(Started);
	TestFalse(TEXT("No actor location survives concurrent teardown"), Cache.ObjLocationList.Contains(TestActor));
	TestFalse(TEXT("No component location survives concurrent teardown"), Cache.ObjLocationList.Contains(TestComponent));
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FTsRepLocationResetAndUnregistered,
	"RepMultiThreads.ObjectLocationLifetime.ResetAndUnregisteredMovement",
	EAutomationTestFlags_ApplicationContextMask | EAutomationTestFlags::ProductFilter)
bool FTsRepLocationResetAndUnregistered::RunTest(const FString&)
{
	auto Cache = MakeUnique<FTsRepCache>();
	const auto Missing = Cache->CaptureObjectLocationLifetime(TestActor);
	Cache->RegisterObjectLocationLifetime(TestActor);
	TestFalse(TEXT("An update captured before registration is not adopted by a later lifetime"),
		Cache->TrySaveObjectLocation(TestActor, Missing, OldLocation));
	const auto Old = Cache->CaptureObjectLocationLifetime(TestActor);
	Cache->TrySaveObjectLocation(TestActor, Old, OldLocation);
	Cache->Clear();
	TestFalse(TEXT("Cache reset removes location"), Cache->ObjLocationList.Contains(TestActor));
	Cache->RegisterObjectLocationLifetime(TestActor);
	TestFalse(TEXT("Pre-reset movement cannot affect the new lifetime"),
		Cache->TrySaveObjectLocation(TestActor, Old, OldLocation));
	TestTrue(TEXT("Post-reset movement works"),
		Cache->TrySaveObjectLocation(TestActor, Cache->CaptureObjectLocationLifetime(TestActor), NewLocation));
	return true;
}
#endif
