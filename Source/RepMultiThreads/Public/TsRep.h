// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Copyright Epic Games, Inc. All Rights Reserved.
#pragma once

#include "CoreMinimal.h"
#include "Engine/World.h"
#include "Containers/Queue.h"
#include "GameFramework/GameModeBase.h"
#include "UObject/CoreNetTypes.h"
#include "UObject/UObjectIterator.h"
#include "TsRepThread.h"
#include "TsRepNetGUID.h"
#include "TsRepReliableRpcTracker.h"
#include "Net/UnrealNetwork.h"
#include "Net/Core/PushModel/PushModel.h"
#include "RepUtils.h"
#include "TsRepRelevancySavePolicy.h"
#include "TsRepIPv6Diagnostics.h"
#include <type_traits>
#include "TsRep.generated.h"

// Preserve the native macro API. The member pointer supplies the declared argument
// types, including references. Each argument is evaluated exactly once.
#define RMT_INVOKE_RPC(Obj, Method, Condition, ...) \
	FTsRepRPC::Invoke((Obj), &std::remove_cvref_t<decltype(*(Obj))>::Method, \
		TEXT(#Method), Condition __VA_OPT__(,) __VA_ARGS__)

#define RPC_ZERO_PARAMS(Obj, Method) RMT_INVOKE_RPC(Obj, Method, RPCCOND_None)
#define RPC_ONE_PARAMS(Obj, Method, A) RMT_INVOKE_RPC(Obj, Method, RPCCOND_None, A)
#define RPC_TWO_PARAMS(Obj, Method, A, B) RMT_INVOKE_RPC(Obj, Method, RPCCOND_None, A, B)
#define RPC_THREE_PARAMS(Obj, Method, A, B, C) RMT_INVOKE_RPC(Obj, Method, RPCCOND_None, A, B, C)
#define RPC_FOUR_PARAMS(Obj, Method, A, B, C, D) RMT_INVOKE_RPC(Obj, Method, RPCCOND_None, A, B, C, D)
#define RPC_FIVE_PARAMS(Obj, Method, A, B, C, D, E) RMT_INVOKE_RPC(Obj, Method, RPCCOND_None, A, B, C, D, E)
#define RPC_ZERO_PARAMS_SKIPOWNER(Obj, Method) RMT_INVOKE_RPC(Obj, Method, RPCCOND_SkipOwner)
#define RPC_ONE_PARAMS_SKIPOWNER(Obj, Method, A) RMT_INVOKE_RPC(Obj, Method, RPCCOND_SkipOwner, A)
#define RPC_TWO_PARAMS_SKIPOWNER(Obj, Method, A, B) RMT_INVOKE_RPC(Obj, Method, RPCCOND_SkipOwner, A, B)

// The struct overloads accept an existing native parameter frame.
#define RPC_STRUCT(Obj, Method, StructType, Frame) \
	FTsRep::RPC().Exec(Obj, (Obj)->FindFunctionChecked(TEXT(#Method)), reinterpret_cast<uint8*>(&const_cast<StructType&>(Frame)))
#define RPC_STRUCT_SKIPOWNER(Obj, Method, StructType, Frame) \
	FTsRep::RPC().Exec(Obj, (Obj)->FindFunctionChecked(TEXT(#Method)), reinterpret_cast<uint8*>(&const_cast<StructType&>(Frame)), RPCCOND_SkipOwner)

#define REGISTER_ASYNC_PUBLIC_PROPERTY(v) \
	REGISTER_ASYNC_PROPERTY(ThisClass, v, COND_None, true)

#define REGISTER_ASYNC_PRIVATE_PROPERTY(v) \
	REGISTER_ASYNC_PROPERTY(ThisClass, v, COND_AutonomousOnly, true)

#define REGISTER_ASYNC_SIMULATED_PROPERTY(v) \
	REGISTER_ASYNC_PROPERTY(ThisClass, v, COND_SkipOwner, true)

#define REGISTER_ASYNC_NOTREPLICATE_PROPERTY(v) \
	REGISTER_ASYNC_PROPERTY(ThisClass, v, COND_Never, true)

#define REGISTER_ASYNC_PUBLIC_PROPERTY_NO_COMPARE(v) \
	REGISTER_ASYNC_PROPERTY(ThisClass, v, COND_None, false)

#define REGISTER_ASYNC_PRIVATE_PROPERTY_NO_COMPARE(v) \
	REGISTER_ASYNC_PROPERTY(ThisClass, v, COND_AutonomousOnly, false)

#define REGISTER_ASYNC_SIMULATED_PROPERTY_NO_COMPARE(v) \
	REGISTER_ASYNC_PROPERTY(ThisClass, v, COND_SkipOwner, false)

#define REGISTER_ASYNC_NOTREPLICATE_PROPERTY_NO_COMPARE(v) \
	REGISTER_ASYNC_PROPERTY(ThisClass, v, COND_Never, false)

#define REGISTER_ASYNC_PROPERTY(c, v, cond, b) \
	FTsRep::Cache().AddRepProperty(c::StaticClass(), GET_MEMBER_NAME_CHECKED(c, v).ToString(), cond, b)

#define PUSH_ASYNC_PROPERTY(o, k) \
	FTsRepBpUtils::DoNoComparePush((o), TEXT(#k))

struct FBlueprintVariableRepData;

#define GENERATED_NS_HEADER() \
	private:\
        FTsRepArchive TsRepArchive;\
		bool bFromOtherWorld = false;\
		bool bRegisterFinish = false;\
        bool bPropertyRegisterFinish = false;\
        FString SavedDebugStr;\
		TArray<FBlueprintVariableRepData> BPReps;\
        TSet<uint32> CachedRegisteredObjs;\
	public:\
		virtual FTsRepArchive* GetTsRepArchive() override;\
		virtual bool ExecuteDelegate(const FString& Key, void* Value, ETsNetSerializationParamType Type, int32 DataSize) override;\
		virtual bool ExecuteRPC(const uint16 InMsgId, const TArray<uint8>& InBuffer) override;\
		virtual bool ExecuteRPC(const FNetworkGUID& InObjGUID, const uint16 InMsgId, const TArray<uint8>& InBuffer) override { return false; }\
		virtual bool ExecuteRawData(const uint16 InFromDSPort, const uint16 InMsgId, const TArray<uint8>& InBuffer) override { return false; }\
		virtual void Ack(const FTsRepArchive* TsRepArchive, const uint64 NewPlayer, uint8 PropertyIndex) override;\
		virtual void BeginPlay() override;\
		virtual void EndPlay(const EEndPlayReason::Type EndPlayReason) override;\
		virtual bool IsFromOtherWorld() override { return bFromOtherWorld; }\
		virtual void MarkFromOtherWorld(bool Value) override { bFromOtherWorld = Value; }\
		virtual bool IsRegisterFinish() override { return bRegisterFinish; }\
		virtual void MarkRegisterFinish() override { bRegisterFinish = true; }\
        virtual void UnRegister() override { bRegisterFinish = false; }\
        virtual bool IsPropertyFinishRegistered() override { return bPropertyRegisterFinish; }\
        virtual void SetPropertyFinishRegistered() override { bPropertyRegisterFinish = true; }\
        virtual void SetDebugStr(const FString& InStr) override { SavedDebugStr = InStr; }\
        virtual FString GetDebugStr() override { return SavedDebugStr; }\
		virtual uint64 GetReplayNetGUID() override { return (uint64)ReplayNetGUID; }\
		virtual void SetReplayNetGUID(const FNetworkGUID& InNetGUID) override;\
        static void IterateObjects(TArray<ITsRepExecObject*>& OutObjs);\
		virtual void TickCompare() override;\
		virtual TArray<FBlueprintVariableRepData>& GetBPReps() override { return BPReps; }\
		void HandlePostLoginEvent(AGameModeBase* GameMode, APlayerController* NewPlayerController);\
        virtual bool IsReplicated() const override { return GetIsReplicated(); }\
        virtual bool IsObjNetGUIDRegistered(UObject* InObj) override { return InObj && CachedRegisteredObjs.Contains(FTsRepUtils::GetUniqueID(InObj)); };\
        virtual void SetObjNetGUIDRegistered(UObject* InObj) override { if (InObj) { CachedRegisteredObjs.Add(FTsRepUtils::GetUniqueID(InObj)); } };\

#define GENERATED_DELEGATE_METHOD(ClassName) \
	bool ClassName::ExecuteDelegate(const FString& Key, void* Value, ETsNetSerializationParamType Type, int32 DataSize)\
	{\
		return FTsRepBpUtils::ApplyProperty(this, Key, Value, Type);\
	}\
	bool ClassName::ExecuteRPC(const uint16 InMsgId, const TArray<uint8>& InBuffer)\
	{\
		return OnTsRPCRepDelegate.ExecuteIfBound(InMsgId, InBuffer);\
	}\

#define GENERATED_NS_BODY(ClassName) \
	ClassName::ClassName(const FObjectInitializer& ObjectInitializer) : Super(ObjectInitializer)\
	{\
        if (IsInGameThread()) UTsRepExecObject::ObjectsIteratorMethodPtr.Add(&ClassName::IterateObjects);\
	}\
	void ClassName::SetReplayNetGUID(const FNetworkGUID& InNetGUID) \
	{ \
		const int64 Previous = ReplayNetGUID; \
		const int64 NewId = static_cast<int64>(InNetGUID.ObjectId); \
		ReplayNetGUID = Previous == NewId ? -NewId : NewId; \
		if (Previous != ReplayNetGUID) { MARK_PROPERTY_DIRTY_FROM_NAME(ThisClass, ReplayNetGUID, this); } \
	} \
	void ClassName::TickCompare() \
	{ \
		FTsRepBpUtils::DoTickCompare(this, BPReps); \
	} \
	void ClassName::IterateObjects(TArray<ITsRepExecObject*>& OutObjs)\
	{\
		for (TObjectIterator<ClassName> It; It; ++It)\
		{\
			OutObjs.Add(*It);\
		}\
	}\
	void ClassName::BeginPlay()\
	{\
		Super::BeginPlay();\
        if (!IsReplicated() || !FTsRep::IsValid()) { return; }\
		if (!IsPropertyFinishRegistered()) FTsRepBpUtils::PropertyRegister(this);\
		FTsRep::Instance().PrevAddTsRepObj(this);\
		FGameModeEvents::GameModePostLoginEvent.AddUObject(this, &ThisClass::HandlePostLoginEvent);\
		UE_LOG(LogNet, Log, TEXT("%s(NetGUID:%llu): %s ObjUniqueId[%u]."), ANSI_TO_TCHAR(__FUNCTION__), FTsRepUtils::GetNetGUID(this).ObjectId, *GetName(), GetUniqueID()) \
	}\
	void ClassName::EndPlay(const EEndPlayReason::Type EndPlayReason)\
	{\
		Super::EndPlay(EndPlayReason);\
        if (!IsReplicated()) { return; }\
		FGameModeEvents::GameModePostLoginEvent.RemoveAll(this);\
		if (!FTsRep::IsValid()) { return; }\
		FTsRep::Instance().PostRemoveTsRepObj(this);\
		FTsRep::Thread()[ERepFun_Main]->ClearObj(FTsRepUtils::GetUniqueID(this));\
	};\
	FTsRepArchive* ClassName::GetTsRepArchive() { return &TsRepArchive; };\
	void ClassName::Ack(const FTsRepArchive* InTsRepArchive, const uint64 NewPlayer, uint8 PropertyIndex)\
	{\
		if (IsFromOtherWorld()) { return; } \
		if (const auto OuterInterface = Cast<ITsRepExecObject>(GetOuter()); OuterInterface && OuterInterface->IsFromOtherWorld()) { return; } \
		bool bAutonomous = false; \
		AActor* Actor = Cast<AActor>(static_cast<UObject*>(this)); \
		if (!Actor) { Actor = Cast<AActor>(this->GetOuter()); } \
		if (Actor) { bAutonomous = Actor->GetLocalRole() == ROLE_AutonomousProxy; } \
		if (!GetTsRepArchive()->HasReceivedSomething(PropertyIndex) || GetTsRepArchive()->IsReliable(PropertyIndex, bAutonomous)) { \
			if (this->GetWorld() && this->GetWorld()->NetDriver && this->GetWorld()->NetDriver->GuidCache.IsValid())\
			{\
				auto ObjGUID = this->GetWorld()->NetDriver->GuidCache->GetNetGUID(this);\
				FTsRep::Thread()[ERepFun_Main]->ServerAck(ObjGUID, PropertyIndex);\
			}\
		};\
	};\
	void ClassName::GetLifetimeReplicatedProps(TArray<FLifetimeProperty>& OutLifetimeProps) const\
	{\
		Super::GetLifetimeReplicatedProps(OutLifetimeProps);\
		constexpr FDoRepLifetimeParams Params { COND_ReplayOnly, REPNOTIFY_OnChanged, true };\
		DOREPLIFETIME_WITH_PARAMS_FAST(ThisClass, ReplayNetGUID, Params);\
	}\
	GENERATED_DELEGATE_METHOD(ClassName)\
	void ClassName::HandlePostLoginEvent(AGameModeBase* GameMode, APlayerController* NewPlayerController)\
	{\
		FTsRepBpUtils::DoHandlePlayerLogin(Cast<UObject>(this), NewPlayerController);\
	}

DECLARE_DYNAMIC_DELEGATE_TwoParams(FOnTsRPCRepDelegate, const uint16, MsgId, const TArray<uint8>&, Value);
DECLARE_DYNAMIC_DELEGATE_ThreeParams(FOnTsRawDataRepDelegate, const uint16, FromDSPort, const uint16, MsgId, const TArray<uint8>&, Value);
DECLARE_DYNAMIC_DELEGATE_ThreeParams(FOnTsRPCObjSpecificRepDelegate, UObject*, ToObj, const uint16, MsgId, const TArray<uint8>&, Value);

DECLARE_DYNAMIC_DELEGATE_OneParam(FOnObjNeibourHoodChangedDelegate, const TArray<UObject*>&, ToObjs);

class ITsRepExecObject;
struct FTsRepNetGUID;
extern int32 GClearCachedCurrentFrames;
extern bool GIsInvalidAddNetTypeOptimizationEnabled;

typedef void(*ObjectsIteratorMethodPtr)(TArray<ITsRepExecObject*>&);

UINTERFACE(BlueprintType)
class REPMULTITHREADS_API UTsRepExecObject : public UInterface
{
	GENERATED_BODY()
public:
	static TSet<ObjectsIteratorMethodPtr> ObjectsIteratorMethodPtr;
};

class REPMULTITHREADS_API ITsRepExecObject
{
	GENERATED_BODY()
public:
	virtual FTsRepArchive* GetTsRepArchive() = 0;
	virtual bool ExecuteRPC(const uint16 InMsgId, const TArray<uint8>& InBuffer) = 0;
	virtual bool ExecuteRPC(const FNetworkGUID& InObjGUID, const uint16 InMsgId, const TArray<uint8>& InBuffer) = 0;
	virtual bool ExecuteRawData(const uint16 InFromDSPort, const uint16 InMsgId, const TArray<uint8>& InBuffer) = 0;
	virtual bool ExecuteDelegate(const FString& Key, void* Value, ETsNetSerializationParamType Type, int32 DataSize) = 0;
	virtual void Ack(const FTsRepArchive* InTsRepArchive, const uint64 NewPlayer, uint8 PropertyIndex) = 0;
	virtual uint64 GetReplayNetGUID() = 0;
	virtual void SetReplayNetGUID(const FNetworkGUID& InNetGUID) = 0;
    virtual bool IsFromOtherWorld() = 0;
	virtual void MarkFromOtherWorld(bool Value) = 0;
    virtual bool IsRegisterFinish() = 0;
    virtual void MarkRegisterFinish() = 0;
    virtual void UnRegister() = 0;
    virtual bool IsPropertyFinishRegistered() = 0;
    virtual void SetPropertyFinishRegistered() = 0;
    virtual void SetDebugStr(const FString& InStr) = 0;
    virtual FString GetDebugStr() = 0;
	virtual void TickCompare() = 0;
    virtual TArray<FBlueprintVariableRepData>& GetBPReps() = 0;
    virtual bool IsReplicated() const = 0;
    virtual bool IsObjNetGUIDRegistered(UObject* InObj) = 0;
    virtual void SetObjNetGUIDRegistered(UObject* InObj) = 0;
};

UINTERFACE(BlueprintType)
class REPMULTITHREADS_API URPCNativeExec : public UInterface
{
    GENERATED_BODY()
};

class REPMULTITHREADS_API IRPCNativeExec
{
    GENERATED_BODY()
public:
	virtual bool ExecNativeRPC(UFunction* InFunc, void* InBuffer, SIZE_T InBufferSize) = 0;
};

class FTsRepObjectIterator
{
	TArray<ITsRepExecObject*> ObjList;
	int32 CurrentIndex = 0;
public:
	FTsRepObjectIterator()
	{
        check(IsInGameThread());
		for (const auto MethodPtr : UTsRepExecObject::ObjectsIteratorMethodPtr)
		{
			MethodPtr(ObjList);
		}
	}
	void operator++()
	{
		++CurrentIndex;
	}
	explicit operator bool() const
	{
		return CurrentIndex < ObjList.Num();
	}
	ITsRepExecObject* operator*()
	{
		return CurrentIndex < ObjList.Num() ? ObjList[CurrentIndex] : nullptr;
	}
};

inline uint32 GetTypeHash( ObjectsIteratorMethodPtr & ObjItrPtr )
{
	const void* Ptr = reinterpret_cast<void*>(ObjItrPtr);
	return PointerHash(Ptr);
}
inline uint32 GetTypeHash( ObjectsIteratorMethodPtr const& ObjItrPtr )
{
	return GetTypeHash(const_cast<ObjectsIteratorMethodPtr&>(ObjItrPtr));
}

UINTERFACE(BlueprintType)
class REPMULTITHREADS_API UGameNetDriverInterface : public UInterface
{
	GENERATED_BODY()
};

class REPMULTITHREADS_API IGameNetDriverInterface
{
	GENERATED_BODY()
public:
	virtual UObject* GetObject(const uint64 InNetGUIDValue) const { return nullptr; }
};

struct REPMULTITHREADS_API FTsRepThreadPair
{
	// Constructor
	FTsRepThreadPair();

	// Delete copy operations since TUniquePtr is not copyable
	FTsRepThreadPair(const FTsRepThreadPair&) = delete;
	FTsRepThreadPair& operator=(const FTsRepThreadPair&) = delete;

	// Add move operations
	FTsRepThreadPair(FTsRepThreadPair&& Other) noexcept
		: Runnable(MoveTemp(Other.Runnable))
		, Thread(MoveTemp(Other.Thread))
	{
	}

    void Init(ETsRepFunType InType);

	FTsRepThreadPair& operator=(FTsRepThreadPair&& Other) noexcept
	{
		if (this != &Other)
		{
			Runnable = MoveTemp(Other.Runnable);
			Thread = MoveTemp(Other.Thread);
		}
		return *this;
	}

	FTsRepRunnable* Get() const;
	// Collection shutdown calls these in separate all-worker passes so no runnable/global state is
	// destroyed while a sibling worker is still unwinding.
	void RequestStop();
	void Join();
	void Stop();
	bool IsValid() const;
	TUniquePtr<FTsRepRunnable> Runnable = nullptr;
	TUniquePtr<FRunnableThread> Thread = nullptr;
};

// Only need to Construct on Client.
struct REPMULTITHREADS_API FTsRepDividedPacketDataBuffer
{
	~FTsRepDividedPacketDataBuffer();
	void Init(const void* InData, SIZE_T InDataSize);
	void* Data = nullptr;
	SIZE_T DataSize = 0;
};
struct REPMULTITHREADS_API FTsRepDividedPacketData
{
	uint16 DividedPacketID = 0;
	uint8 DividedPacketCount = 0;
	// Every fragment of one divided packet must belong to the same decoded wire session. Legacy
	// session-less fragments remain representable for replay/compatibility, but live receive paths
	// must require bHasWireSession and match the manager's ActiveWireSessionId before accepting them.
	uint64 WireSessionId = 0;
	bool bHasWireSession = false;
	// Whole-message checksum carried in every fragment header (all fragments carry the same value).
	// Recomputed over the reassembled payload in GetFullPacketData to detect a corrupt/misordered/
	// truncated transfer. bHasCRC records whether the SENDER included it (its tsrep.PacketCRC was on);
	// when false the fragments carried no checksum and the re-emitted Full header must omit it too.
	// See FTsRepWriter_BunchData::SerializePacketHeader.
	uint16 FullPacketCRC16 = 0;
	bool bHasCRC = false;
	TMap<uint8, FTsRepDividedPacketDataBuffer> DividedPacketBufferList;
	bool Add(
		uint64 InWireSessionId,
		bool bInHasWireSession,
		uint8 InPosition,
		uint8 InCount,
		const void* InData,
		SIZE_T InDataSize,
		uint16 InFullPacketCRC16,
		bool bInHasCRC);
	SIZE_T GetFullPacketData(FTsRepWriter& OutWriter);
	bool IsReadyToExtract() const
	{
		return DividedPacketCount > 0 && DividedPacketCount == DividedPacketBufferList.Num();
	}
};
struct REPMULTITHREADS_API FTsRepDividedPacketManager
{
	SIZE_T GetValidPacket(FTsRepWriter& OutWriter, uint16& OutDividedPacketID);
	bool Add(
		uint64 InWireSessionId,
		bool bInHasWireSession,
		uint16 InDividedPacketID,
		uint8 InPosition,
		uint8 InCount,
		void* InData,
		SIZE_T InDataSize,
		uint16 InFullPacketCRC16,
		bool bInHasCRC);
    void Remove(uint16 InDividedPacketID);
	// Starts a new live wire epoch. Implementations must discard every partial packet before publishing
	// InWireSessionId; zero means no active live session and is also the state restored by Clear().
	void ResetForSession(uint64 InWireSessionId);
	void Clear();
	uint64 GetActiveWireSessionId() const { return ActiveWireSessionId; }
	uint64 ActiveWireSessionId = 0;
	TMap<uint16, FTsRepDividedPacketData> DividedPacketDataList;
};

struct FServerBroadcastClientsData final : TThreadSingleton<FServerBroadcastClientsData>
{
	enum class EEndpointOwnership : uint8
	{
		Available,
		OwnedByClient,
		OwnedByOtherClient,
	};

	// Public Interfaces.
	bool Contains(PLAYER_UNIQUE_TYPE InUniquePlayerId) const;
	// bool ContainsObj(OBJECT_UNIQUE_TYPE InObjUniqueId) const;
    bool IsValid(PLAYER_UNIQUE_TYPE InUniquePlayerId) const;
	bool IsEndpointOccupied(const FTsRepEndpointKey& InEndpoint) const;
	bool OwnsEndpoint(const FTsRepEndpointKey& InEndpoint, PLAYER_UNIQUE_TYPE InUniquePlayerId) const;
	bool OwnsPrimarySession(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint64 InPrimarySessionToken) const;
	uint64 GetEndpointGeneration(PLAYER_UNIQUE_TYPE InUniquePlayerId) const;
	uint64 GetPrimarySessionToken(PLAYER_UNIQUE_TYPE InUniquePlayerId) const;
	bool OwnsRoute(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint64 InEndpointGeneration,
		uint64 InPrimarySessionToken) const;
	bool IsHandshakeAccepted(PLAYER_UNIQUE_TYPE InUniquePlayerId) const;
	EEndpointOwnership GetEndpointOwnership(const FTsRepEndpointKey& InEndpoint, PLAYER_UNIQUE_TYPE InUniquePlayerId) const;
	bool IsRelevancyFor(PLAYER_UNIQUE_TYPE InUniquePlayerId, OBJECT_UNIQUE_TYPE InObjUniqueId) const;
    std::shared_ptr<TsRepClientFlowControl::FReplayRecordingState> GetReplayRecording() const
    {
        const auto* Client = ServerBroadcastClients.Find(REPLAY_CLIENT_UNIQUE_ID);
        return Client ? Client->Get().ReplayRecording : nullptr;
    }
	bool IsOnlyReplayClientLeft() const;
	bool IsReplayClientInactive() const;

	FVector GetPlayerLocation(PLAYER_UNIQUE_TYPE InUniquePlayerId);
	TArray<PLAYER_UNIQUE_TYPE> GetKeys() const;
	TArray<PLAYER_UNIQUE_TYPE> GetValidKeys() const;
	TArray<PLAYER_UNIQUE_TYPE> GetDeadKeys() const;
	// Authoritative-liveness GC helper (Main thread). Given the set of ids that currently have a live
	// UNetConnection, stamps/clears each entry's FirstSeenOrphanTimeSeconds and returns the ids that
	// have been orphaned (absent from the live set) for longer than InGraceSeconds. REPLAY_CLIENT is
	// never considered orphaned (it has no UNetConnection by design).
	TArray<PLAYER_UNIQUE_TYPE> GetOrphanedKeys(const TSet<PLAYER_UNIQUE_TYPE>& InLivePlayerIds, double InGraceSeconds);
	int32 Num() const { return ServerBroadcastClients.Num(); }
	FString ToString(PLAYER_UNIQUE_TYPE InUniquePlayerId);
	FString ToString();
	// END.

	// Only Main Thread.
	void AddCachedRawData(PLAYER_UNIQUE_TYPE InUniquePlayerId, const EServerRawDataType InRawDataType,
		uint16 InRawDataPacketID, const void* InData, SIZE_T InDataSize, int32 InPriority = 10,
		int32 InRetryCount = NO_NEED_RETRY,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe> InWireSchemaEpoch = nullptr,
		uint32 InWireSchemaGeneration = 0);
	void UpdateCachedRawDataRetryCount(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint16 InRawDataPacketID, int32 InRetryCount);
	void AddCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint16 InDividedPacketId, const void* InData, SIZE_T InDataSize, int32 InRetryCount);
	TArray<uint8> FetchCachedRawData(PLAYER_UNIQUE_TYPE InUniquePlayerId,
		EServerRawDataType& OutRawDataType, uint16 InMissingRawDataPacketID,
		SIZE_T& OutRawDataSize, int32& OutRetryCount,
		TSharedPtr<const FTsRepWireSchemaEpoch, ESPMode::ThreadSafe>* OutWireSchemaEpoch = nullptr,
		uint32* OutWireSchemaGeneration = nullptr);
	void ClearCachedRawData(PLAYER_UNIQUE_TYPE InUniquePlayerId);
	TArray<uint8> FetchCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint16 InMissingDividedPacketID, SIZE_T& OutRawDataSize, int32& OutRetryCount);
	void ClearCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint16 AckedDividedPacketID);
	// Paired with FTsRepInstance::RequestDividedPacketIdReset: the watermark reset invalidates every
	// cached divided packet for this player, so they must be dropped in the same breath.
	void ClearAllCachedDividedPacketData(PLAYER_UNIQUE_TYPE InUniquePlayerId);
	int32 GetCachedRawDataCount() const;
	// Per-player cached raw packet count (0 if the player has no broadcast entry). Used by the
	// seamless-travel reset metric to record how many stale packets it purged.
	int32 GetCachedRawDataCount(PLAYER_UNIQUE_TYPE InUniquePlayerId) const;
	int32 GetCachedDividedPacketDataCount() const;
	int32 SendBuffer(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint8 InPriority, void* InData, SIZE_T InDataSize);
	bool TickHandshake(PLAYER_UNIQUE_TYPE InUniquePlayerId);
	// END.

	double GetHandshakeFinishElapsedSeconds(PLAYER_UNIQUE_TYPE InUniquePlayerId) const;

	// Ops.
	bool AcceptConnection(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint64 InEndpointGeneration,
		uint64 InPrimarySessionToken);
	bool UndoHandshake(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint64 InEndpointGeneration,
		uint64 InPrimarySessionToken);
	bool Destroy(PLAYER_UNIQUE_TYPE InUniquePlayerId, uint64 InEndpointGeneration,
		uint64 InPrimarySessionToken);
	bool Add(PLAYER_UNIQUE_TYPE InUniquePlayerId, const int32 InUniqueId, const FString& InIp,
		uint16 InPort, uint64 InEndpointGeneration, uint64 InPrimarySessionToken);
	bool Add(PLAYER_UNIQUE_TYPE InUniquePlayerId, int32 InUniqueId,
		const FTsRepEndpointKey& InEndpoint, uint64 InEndpointGeneration, uint64 InPrimarySessionToken);
	//void ClearObj(OBJECT_UNIQUE_TYPE InObjUniqueId);
	//void ClearObj(PLAYER_UNIQUE_TYPE InUniquePlayerId, OBJECT_UNIQUE_TYPE InObjUniqueId);
	void UpdateLastActiveTimeSeconds(PLAYER_UNIQUE_TYPE InUniquePlayerId);
	//void UpdatePlayerLocation(PLAYER_UNIQUE_TYPE InUniquePlayerId, const FVector& InLocation);
	//bool AddRelevancyObj(PLAYER_UNIQUE_TYPE InUniquePlayerId, const OBJECT_UNIQUE_TYPE InObjUniqueId, const uint64 InCurrentFrameCounter);
	//void ClearObjRelevancy(const uint64 InCurrentFrameCounter);
	// END.

	// Contain Socket,Handshake,Relevancy infos.
	TMap<PLAYER_UNIQUE_TYPE, TSharedRef<FServerSideClientInfo>> ServerBroadcastClients;

	int32 GenerateUniqueId();
    uint16 CurrentPacketId = 0;
    uint16 GeneratePacketId(const uint64 InPlayerUniqueId);
    uint16 GetPacketId(const uint64 InPlayerUniqueId) const;
    void SetPacketIdInGameThread(const uint64 InPlayerUniqueId, uint16 InPacketId);
	void ResetPacketId(const uint64 InPlayerUniqueId);
	bool IsUniqueIdInUse(int32 InUniqueId) const;
};

struct FObjGUIDCacheData final : TThreadSingleton<FObjGUIDCacheData>
{
	FTsRepNetGUIDPairData& operator[](OBJECT_UNIQUE_TYPE InObjUniqueId);
	void Set(OBJECT_UNIQUE_TYPE InObjUniqueId, const FTsRepNetGUIDPairData& InTsRepNetGUIDPairData);
	bool Contains(OBJECT_UNIQUE_TYPE InObjUniqueId) const;
	void Remove(OBJECT_UNIQUE_TYPE InObjUniqueId);
	OBJECT_UNIQUE_TYPE& Add(const FNetworkGUID& InNetGUID);
	OBJECT_UNIQUE_TYPE& operator[](const FNetworkGUID& InNetGUID);
	bool Contains(const FNetworkGUID& InNetGUID) const;
    void AddChild(const FNetworkGUID& InOuterNetGUID, const FNetworkGUID& InChildNetGUID);
	void Remove(const FNetworkGUID& InNetGUID);

	FString GetObjName(OBJECT_UNIQUE_TYPE InObjUniqueId);

	FString GetObjName(const FNetworkGUID& InNetGUID);

    OBJECT_UNIQUE_TYPE GetObjUniqueId(const FNetworkGUID& InNetGUID) const;
	// Recovery-only lookup. Validate both directions and repair a missing/stale reverse index
	// from an unambiguous forward entry; never guess an object from its name.
	OBJECT_UNIQUE_TYPE ResolveObjUniqueIdForResend(const FNetworkGUID& InNetGUID, bool& bOutRepaired);

    double GetDistance(OBJECT_UNIQUE_TYPE InObjUniqueId, PLAYER_UNIQUE_TYPE InPlayerUniqueId);

	// Read-only accessor for the ObjectGUIDLookupMap entry, or nullptr when the object is unknown.
	// Hot loops that touch several of the per-object queries below (relevancy, parent, cull distance)
	// should resolve the entry ONCE through this and pass the pointer to the *Pair overloads instead
	// of calling each query by id -- every by-id query re-hashes the same key, and the ObjPlayer tick
	// ran ~6 of them per (player, object) pair.
	//
	// Lifetime: the returned pointer is invalidated by anything that inserts into
	// ObjectGUIDLookupMap -- Set()/Add()/Read(), and SaveRelevancy() (its FindOrAdd inserts when the
	// object has no entry yet). Do not hold it across those calls.
	const FTsRepNetGUIDPairData* Find(OBJECT_UNIQUE_TYPE InObjUniqueId) const
	{
		return ObjectGUIDLookupMap.Find(InObjUniqueId);
	}

    bool SaveRelevancy(PLAYER_UNIQUE_TYPE InPlayerUniquId, OBJECT_UNIQUE_TYPE InObjUniqueId);

	void RemoveRelevancy(PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjUniqueId);

	void RemoveRelevancy(PLAYER_UNIQUE_TYPE InPlayerUniqueId);

	TArray<OBJECT_UNIQUE_TYPE> GetObjUniqueIds(PLAYER_UNIQUE_TYPE InPlayerUniqueId) const;

	bool IsOwner(PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjUniqueId) const;

	bool IsRelevancy(PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjUniqueId) const;

	// Pointer form of IsRelevancy for callers that already resolved the entry via Find(). Identical
	// semantics; saves the map lookup plus the five re-lookups the by-id version performed.
	static bool IsRelevancyPair(const FTsRepNetGUIDPairData& InPair, PLAYER_UNIQUE_TYPE InPlayerUniqueId)
	{
		if (InPair.bOnlyRelevancyToOwner && InPair.OwnerPlayerUniqueId != InPlayerUniqueId)
		{
			return false;
		}
		if (InPair.bAlwaysRelevant)
		{
			return true;
		}
		return InPair.OwnerPlayerUniqueId == InPlayerUniqueId ||
			InPair.PlayersHasRelevancy.Contains(InPlayerUniqueId);
	}

	bool IsAlwaysRelevant(OBJECT_UNIQUE_TYPE InObjUniqueId) const;

    bool IsOnlyRelevancyToOwner(OBJECT_UNIQUE_TYPE InObjUniqueId) const;

    // Debug
	TArray<FString> GetRelevancyObjs_Debug(PLAYER_UNIQUE_TYPE InPlayerUniqueId) const;
    TArray<FString> GetRelevancyPlayers_Debug(PLAYER_UNIQUE_TYPE InPlayerUniqueId) const;
    // End

	void Empty();

	int32 Num() const
	{
		return ObjectGUIDLookupMap.Num();
	}

	//void SaveLocation(const OBJECT_UNIQUE_TYPE InObjUniqueId, const FVector& InLocation);

    /*FVector GetLocation(const OBJECT_UNIQUE_TYPE InObjUniqueId);
    bool GetLocation(const OBJECT_UNIQUE_TYPE InObjUniqueId, FVector_NetQuantize& OutLocation);*/

    double GetNetCullDistanceSquared(const OBJECT_UNIQUE_TYPE InObjUniqueId) const;

	// Pointer form of GetNetCullDistanceSquared (see Find()).
	static double GetNetCullDistanceSquaredPair(const FTsRepNetGUIDPairData& InPair);

    void GetComponentObjects(const OBJECT_UNIQUE_TYPE InObjUniqueId, TSet<OBJECT_UNIQUE_TYPE>& OutCompnentObjects);

    OBJECT_UNIQUE_TYPE GetParentObjUniqueId(const OBJECT_UNIQUE_TYPE InObjUniqueId)
    {
        if (const FTsRepNetGUIDPairData* PairData = ObjectGUIDLookupMap.Find(InObjUniqueId))
        {
            return GetParentObjUniqueIdPair(*PairData);
        }
        return 0;
    }

	// Pointer form of GetParentObjUniqueId (see Find()).
	OBJECT_UNIQUE_TYPE GetParentObjUniqueIdPair(const FTsRepNetGUIDPairData& InPair) const
	{
		if (InPair.OuterNetGUID.IsValid())
		{
			if (const OBJECT_UNIQUE_TYPE* Found = ObjectUniqueIdLookupMap.Find(InPair.OuterNetGUID))
			{
				return *Found;
			}
		}
		return 0;
	}
    /*
	FTransform GetTransform(const OBJECT_UNIQUE_TYPE InObjUniqueId)
	{
		if (ObjectGUIDLookupMap.Contains(InObjUniqueId))
		{
			auto& PairData = ObjectGUIDLookupMap[InObjUniqueId];
			if (PairData.OuterNetGUID.IsValid() && ObjectUniqueIdLookupMap.Contains(PairData.OuterNetGUID))
			{
				// Find Parent's Location.
				// Take Parent's Location first if exists.
				if (const auto ParentObjUniqueId = ObjectUniqueIdLookupMap[PairData.OuterNetGUID];
					ObjectGUIDLookupMap.Contains(ParentObjUniqueId))
				{
					if (const auto RetLoc = ObjectGUIDLookupMap[ParentObjUniqueId].ObjLocation;
						!RetLoc.IsZero())
					{
						return FTransform(ObjectGUIDLookupMap[ParentObjUniqueId].ObjRotation, RetLoc);
					}
				}
			}
			return FTransform(PairData.ObjRotation, PairData.ObjLocation);
		}
		return FTransform();
	}*/

	TArray<OBJECT_UNIQUE_TYPE> GetObjKeys() const
	{
		TArray<OBJECT_UNIQUE_TYPE> RetKeys;
		ObjectGUIDLookupMap.GenerateKeyArray(RetKeys);
		return RetKeys;
	}

	FString ToString() const;

	TMap<OBJECT_UNIQUE_TYPE, FTsRepNetGUIDPairData> ObjectGUIDLookupMap;
	TMap<FNetworkGUID, OBJECT_UNIQUE_TYPE> ObjectUniqueIdLookupMap;
    TMap<PLAYER_UNIQUE_TYPE, TSet<OBJECT_UNIQUE_TYPE>> PlayerAlwaysRelevancyObjUniqueIdLookupMap;

	TSet<OBJECT_UNIQUE_TYPE> ObjectUniqueIdAlwaysRelevancyList;

    TMap<FNetworkGUID, TSet<FNetworkGUID>> PendingChildNetGUIDMap;
};

template<typename KeyType, typename ValueType>
class TThreadSafeMapRW
{
    struct FSegment
    {
        TMap<KeyType, ValueType> Map;
        mutable FRWLock SegmentLock;

        FSegment(int32 InitialCapacity = 1024)
        {
            Map.Reserve(InitialCapacity);
        }
    };

    TArray<FSegment> Segments;
    int32 MaxSegments;
    std::atomic<int32> ElementCount;
    mutable FCriticalSection InitSegmentsMutex;

    void EnsureSegmentsInitialized()
    {
        if (Segments.Num() > 0)
        {
            return;
        }

        FScopeLock ScopeLock(&InitSegmentsMutex);
        if (Segments.Num() > 0)
        {
            return;
        }

        const int32 SafeMaxSegments = FMath::Max(1, MaxSegments);
        MaxSegments = SafeMaxSegments;
        Segments.Reserve(SafeMaxSegments);
        for (int32 i = 0; i < SafeMaxSegments; ++i)
        {
            Segments.Emplace(1024);
        }
    }

    static FSegment& GetFallbackSegment()
    {
        static FSegment FallbackSegment(16);
        return FallbackSegment;
    }

    FORCEINLINE int32 HashKey(const KeyType& Key) const
    {
        const_cast<TThreadSafeMapRW*>(this)->EnsureSegmentsInitialized();

        uint32 Hash = GetTypeHash(Key);
        const int32 SegmentCount = FMath::Max(1, Segments.Num());
        return Hash % SegmentCount;
    }

    FSegment& GetSegment(const KeyType& Key)
    {
        EnsureSegmentsInitialized();

        if (Segments.Num() <= 0)
        {
            return GetFallbackSegment();
        }

        int32 SegmentIndex = HashKey(Key);
        return Segments[SegmentIndex];
    }

    const FSegment& GetSegmentConst(const KeyType& Key) const
    {
        const_cast<TThreadSafeMapRW*>(this)->EnsureSegmentsInitialized();

        if (Segments.Num() <= 0)
        {
            return GetFallbackSegment();
        }

        int32 SegmentIndex = HashKey(Key);
        return Segments[SegmentIndex];
    }

public:
    TThreadSafeMapRW(int32 InMaxSegments = 16)
        : MaxSegments(FMath::Max(1, InMaxSegments)), ElementCount(0)
    {
        Segments.Reserve(MaxSegments);
        for (int32 i = 0; i < MaxSegments; ++i)
        {
            Segments.Emplace(1024);
        }
    }

    void Add(const KeyType& Key, const ValueType& Value)
    {
        FSegment& Segment = GetSegment(Key);
        FWriteScopeLock WriteLock(Segment.SegmentLock);
        bool bAlreadyExists = Segment.Map.Contains(Key);
        Segment.Map.Add(Key, Value);
        if (!bAlreadyExists)
        {
            ElementCount.fetch_add(1);
        }
    }

    void Add(const KeyType& Key)
    {
        FSegment& Segment = GetSegment(Key);
        FWriteScopeLock WriteLock(Segment.SegmentLock);
        bool bAlreadyExists = Segment.Map.Contains(Key);
        Segment.Map.Add(Key, ValueType());
        if (!bAlreadyExists)
        {
            ElementCount.fetch_add(1);
        }
    }

    void Remove(const KeyType& Key)
    {
        FSegment& Segment = GetSegment(Key);
        FWriteScopeLock WriteLock(Segment.SegmentLock);
        if (Segment.Map.Remove(Key) > 0)
        {
            ElementCount.fetch_sub(1);
        }
    }

    int32 Num() const
    {
        return ElementCount.load();
    }

    bool Contains(const KeyType& Key)
    {
        const FSegment& Segment = GetSegmentConst(Key);
        FReadScopeLock ReadLock(Segment.SegmentLock);
        return Segment.Map.Contains(Key);
    }

    bool Find(const KeyType& Key, ValueType& OutValue) const
    {
        const FSegment& Segment = GetSegmentConst(Key);
        FReadScopeLock ReadLock(Segment.SegmentLock);
        const ValueType* Value = Segment.Map.Find(Key);
        if (Value)
        {
            OutValue = *Value;
            return true;
        }
        return false;
    }

    bool Fetch(const KeyType& Key, ValueType& OutValue)
    {
        FSegment& Segment = GetSegment(Key);
        FWriteScopeLock WriteLock(Segment.SegmentLock);
        const ValueType* Value = Segment.Map.Find(Key);
        if (Value)
        {
            OutValue = *Value;
            if (Segment.Map.Remove(Key) > 0)
            {
                ElementCount.fetch_sub(1);
            }
            return true;
        }
        return false;
    }

    template<typename Func>
    void ForEachRead(Func&& Lambda) const
    {
        for (const FSegment& Segment : Segments)
        {
            FReadScopeLock ReadLock(Segment.SegmentLock);
            for (const auto& Pair : Segment.Map)
            {
                Lambda(Pair.Key, Pair.Value);
            }
        }
    }

    // Iterator types
    using ConstIterator = typename TMap<KeyType, ValueType>::TConstIterator;
    using Iterator = typename TMap<KeyType, ValueType>::TIterator;

    // Begin and end methods for const iteration
    ConstIterator begin() const {
        TArray<TPair<KeyType, ValueType>> AllElements;
        for (const FSegment& Segment : Segments) {
            FReadScopeLock ReadLock(Segment.SegmentLock);
            for (const auto& Pair : Segment.Map) {
                AllElements.Add(Pair);
            }
        }
        return ConstIterator(AllElements.GetData(), AllElements.GetData() + AllElements.Num());
    }

    ConstIterator end() const {
        TArray<TPair<KeyType, ValueType>> AllElements;
        for (const FSegment& Segment : Segments) {
            FReadScopeLock ReadLock(Segment.SegmentLock);
            for (const auto& Pair : Segment.Map) {
                AllElements.Add(Pair);
            }
        }
        return ConstIterator(AllElements.GetData() + AllElements.Num(), AllElements.GetData() + AllElements.Num());
    }

    Iterator begin() {
        TArray<TPair<KeyType, ValueType>> AllElements;
        for (FSegment& Segment : Segments) {
            FWriteScopeLock WriteLock(Segment.SegmentLock);
            for (auto& Pair : Segment.Map) {
                AllElements.Add(Pair);
            }
        }
        return Iterator(AllElements.GetData(), AllElements.GetData() + AllElements.Num());
    }

    Iterator end() {
        TArray<TPair<KeyType, ValueType>> AllElements;
        for (FSegment& Segment : Segments) {
            FWriteScopeLock WriteLock(Segment.SegmentLock);
            for (auto& Pair : Segment.Map) {
                AllElements.Add(Pair);
            }
        }
        return Iterator(AllElements.GetData() + AllElements.Num(), AllElements.GetData() + AllElements.Num());
    }

    /**
     * Finds an existing value for a key, or adds a new value if the key doesn't exist.
     * This operation is performed atomically with respect to other threads.
     *
     * @param Key - The key to find or add
     * @param ValueToAdd - The value to add if the key doesn't exist
     * @param bKeyExists - Optional output parameter that will be set to true if the key was found, false if it was added
     * @return Reference to the existing value if found, otherwise reference to the newly added value
     */
    ValueType& FindOrAdd(const KeyType& Key, const ValueType& ValueToAdd, bool* bKeyExists = nullptr)
    {
        FSegment& Segment = GetSegment(Key);
        FWriteScopeLock WriteLock(Segment.SegmentLock);

        bool bExists = Segment.Map.Contains(Key);
        if (bKeyExists)
        {
            *bKeyExists = bExists;
        }

        if (!bExists)
        {
            Segment.Map.Add(Key, ValueToAdd);
            ElementCount.fetch_add(1);
        }

        return Segment.Map[Key];
    }

    /**
     * Finds an existing value for a key, or adds a default-constructed value if the key doesn't exist.
     * This operation is performed atomically with respect to other threads.
     *
     * @param Key - The key to find or add
     * @param bKeyExists - Optional output parameter that will be set to true if the key was found, false if it was added
     * @return Reference to the existing value if found, otherwise reference to the newly added value
     */
    ValueType& FindOrAdd(const KeyType& Key, bool* bKeyExists = nullptr)
    {
        return FindOrAdd(Key, ValueType(), bKeyExists);
    }

    void AddOrAssign(const KeyType& Key, const ValueType& Value)
    {
        FSegment& Segment = GetSegment(Key);
        FWriteScopeLock WriteLock(Segment.SegmentLock);

        ValueType* ExistingValue = Segment.Map.Find(Key);
        if (ExistingValue)
        {
            *ExistingValue = Value;
            return;
        }

        Segment.Map.Add(Key, Value);
        ElementCount.fetch_add(1);
    }

    template<typename Func>
    void FindOrAddThen(const KeyType& Key, Func&& Lambda)
    {
        FindOrAddThen(Key, ValueType(), Forward<Func>(Lambda));
    }

    template<typename Func>
    void FindOrAddThen(const KeyType& Key, const ValueType& ValueToAdd, Func&& Lambda)
    {
        FSegment& Segment = GetSegment(Key);
        FWriteScopeLock WriteLock(Segment.SegmentLock);

        ValueType* Value = Segment.Map.Find(Key);
        if (!Value)
        {
            Segment.Map.Add(Key, ValueToAdd);
            ElementCount.fetch_add(1);
            Value = Segment.Map.Find(Key);
        }

        Lambda(*Value);
    }

    template<typename Func>
    bool UpdateIfPresent(const KeyType& Key, Func&& Lambda)
    {
        FSegment& Segment = GetSegment(Key);
        FWriteScopeLock WriteLock(Segment.SegmentLock);

        ValueType* Value = Segment.Map.Find(Key);
        if (!Value)
        {
            return false;
        }

        Lambda(*Value);
        return true;
    }

    /**
     * Removes all elements from the map.
     * This operation acquires write locks on all segments sequentially.
     */
    void Empty()
    {
        for (FSegment& Segment : Segments)
        {
            FWriteScopeLock WriteLock(Segment.SegmentLock);
            Segment.Map.Empty();
        }
        ElementCount.store(0);
    }

    /**
     * Gets all keys from the map as a TArray (thread-safe).
     * This operation acquires read locks on all segments sequentially.
     *
     * @return TArray containing all keys currently in the map
     */
    TArray<KeyType> GetKeys() const
    {
        TArray<KeyType> Result;
        Result.Reserve(ElementCount.load());
        for (const FSegment& Segment : Segments)
        {
            FReadScopeLock ReadLock(Segment.SegmentLock);
            for (const auto& Pair : Segment.Map)
            {
                Result.Add(Pair.Key);
            }
        }
        return Result;
    }
};

template<typename ElementType>
class TThreadSafeArrayRW
{
    struct FSegment
    {
        TArray<ElementType> Array;
        mutable FRWLock SegmentLock;

        FSegment(int32 InitialCapacity = 1024)
        {
            Array.Reserve(InitialCapacity);
        }
    };

    TArray<FSegment> Segments;
    int32 MaxSegments;
    std::atomic<int32> ElementCount;
    std::atomic<int32> NextWriteSegment;
    mutable FCriticalSection InitSegmentsMutex;
    mutable FCriticalSection UniqueOpMutex;

    void EnsureSegmentsInitialized()
    {
        if (Segments.Num() > 0)
        {
            return;
        }

        FScopeLock ScopeLock(&InitSegmentsMutex);
        if (Segments.Num() > 0)
        {
            return;
        }

        const int32 SafeMaxSegments = FMath::Max(1, MaxSegments);
        MaxSegments = SafeMaxSegments;
        Segments.Reserve(SafeMaxSegments);
        for (int32 i = 0; i < SafeMaxSegments; ++i)
        {
            Segments.Emplace(1024);
        }
    }

    static FSegment& GetFallbackSegment()
    {
        static FSegment FallbackSegment(16);
        return FallbackSegment;
    }

    FORCEINLINE int32 GetSafeSegmentCount() const
    {
        const_cast<TThreadSafeArrayRW*>(this)->EnsureSegmentsInitialized();
        return FMath::Max(1, Segments.Num());
    }

    FORCEINLINE int32 PickWriteSegmentIndex()
    {
        EnsureSegmentsInitialized();
        if (Segments.Num() <= 0)
        {
            return 0;
        }

        const int32 SegmentCount = FMath::Max(1, Segments.Num());
        const int32 Current = NextWriteSegment.fetch_add(1);
        return Current % SegmentCount;
    }

    FSegment& GetSegmentByIndex(int32 SegmentIndex)
    {
        EnsureSegmentsInitialized();
        if (Segments.Num() <= 0)
        {
            return GetFallbackSegment();
        }

        const int32 SafeIndex = FMath::Clamp(SegmentIndex, 0, Segments.Num() - 1);
        return Segments[SafeIndex];
    }

    const FSegment& GetSegmentByIndexConst(int32 SegmentIndex) const
    {
        const_cast<TThreadSafeArrayRW*>(this)->EnsureSegmentsInitialized();
        if (Segments.Num() <= 0)
        {
            return GetFallbackSegment();
        }

        const int32 SafeIndex = FMath::Clamp(SegmentIndex, 0, Segments.Num() - 1);
        return Segments[SafeIndex];
    }

public:
    TThreadSafeArrayRW(int32 InMaxSegments = 16)
        : MaxSegments(FMath::Max(1, InMaxSegments))
        , ElementCount(0)
        , NextWriteSegment(0)
    {
        Segments.Reserve(MaxSegments);
        for (int32 i = 0; i < MaxSegments; ++i)
        {
            Segments.Emplace(1024);
        }
    }

    void Add(const ElementType& Element)
    {
        FSegment& Segment = GetSegmentByIndex(PickWriteSegmentIndex());
        FWriteScopeLock WriteLock(Segment.SegmentLock);
        Segment.Array.Add(Element);
        ElementCount.fetch_add(1);
    }

    void Add(ElementType&& Element)
    {
        FSegment& Segment = GetSegmentByIndex(PickWriteSegmentIndex());
        FWriteScopeLock WriteLock(Segment.SegmentLock);
        Segment.Array.Add(MoveTemp(Element));
        ElementCount.fetch_add(1);
    }

    bool AddUnique(const ElementType& Element)
    {
        FScopeLock UniqueScopeLock(&UniqueOpMutex);

        const int32 SegmentCount = GetSafeSegmentCount();
        for (int32 SegmentIndex = 0; SegmentIndex < SegmentCount; ++SegmentIndex)
        {
            const FSegment& Segment = GetSegmentByIndexConst(SegmentIndex);
            FReadScopeLock ReadLock(Segment.SegmentLock);
            if (Segment.Array.Contains(Element))
            {
                return false;
            }
        }

        FSegment& TargetSegment = GetSegmentByIndex(PickWriteSegmentIndex());
        FWriteScopeLock WriteLock(TargetSegment.SegmentLock);
        TargetSegment.Array.Add(Element);
        ElementCount.fetch_add(1);
        return true;
    }

    bool Contains(const ElementType& Element) const
    {
        const int32 SegmentCount = GetSafeSegmentCount();
        for (int32 SegmentIndex = 0; SegmentIndex < SegmentCount; ++SegmentIndex)
        {
            const FSegment& Segment = GetSegmentByIndexConst(SegmentIndex);
            FReadScopeLock ReadLock(Segment.SegmentLock);
            if (Segment.Array.Contains(Element))
            {
                return true;
            }
        }
        return false;
    }

    int32 Remove(const ElementType& Element)
    {
        int32 RemovedCount = 0;
        const int32 SegmentCount = GetSafeSegmentCount();
        for (int32 SegmentIndex = 0; SegmentIndex < SegmentCount; ++SegmentIndex)
        {
            FSegment& Segment = GetSegmentByIndex(SegmentIndex);
            FWriteScopeLock WriteLock(Segment.SegmentLock);
            RemovedCount += Segment.Array.Remove(Element);
        }

        if (RemovedCount > 0)
        {
            ElementCount.fetch_sub(RemovedCount);
        }

        return RemovedCount;
    }

    int32 Num() const
    {
        return ElementCount.load();
    }

    template<typename Func>
    void ForEachRead(Func&& Lambda) const
    {
        const int32 SegmentCount = GetSafeSegmentCount();
        for (int32 SegmentIndex = 0; SegmentIndex < SegmentCount; ++SegmentIndex)
        {
            const FSegment& Segment = GetSegmentByIndexConst(SegmentIndex);
            FReadScopeLock ReadLock(Segment.SegmentLock);
            for (const ElementType& Element : Segment.Array)
            {
                Lambda(Element);
            }
        }
    }

    TArray<ElementType> ToArray() const
    {
        TArray<ElementType> Result;
        Result.Reserve(ElementCount.load());

        const int32 SegmentCount = GetSafeSegmentCount();
        for (int32 SegmentIndex = 0; SegmentIndex < SegmentCount; ++SegmentIndex)
        {
            const FSegment& Segment = GetSegmentByIndexConst(SegmentIndex);
            FReadScopeLock ReadLock(Segment.SegmentLock);
            Result.Append(Segment.Array);
        }

        return Result;
    }

    TArray<ElementType> DrainToArray()
    {
        TArray<ElementType> Result;
        int32 DrainedCount = 0;

        const int32 SegmentCount = GetSafeSegmentCount();
        for (int32 SegmentIndex = 0; SegmentIndex < SegmentCount; ++SegmentIndex)
        {
            FSegment& Segment = GetSegmentByIndex(SegmentIndex);
            FWriteScopeLock WriteLock(Segment.SegmentLock);

            DrainedCount += Segment.Array.Num();
            Result.Append(Segment.Array);
            Segment.Array.Empty();
        }

        if (DrainedCount > 0)
        {
            ElementCount.fetch_sub(DrainedCount);
        }

        return Result;
    }

    void Empty()
    {
        const int32 SegmentCount = GetSafeSegmentCount();
        for (int32 SegmentIndex = 0; SegmentIndex < SegmentCount; ++SegmentIndex)
        {
            FSegment& Segment = GetSegmentByIndex(SegmentIndex);
            FWriteScopeLock WriteLock(Segment.SegmentLock);
            Segment.Array.Empty();
        }
        ElementCount.store(0);
    }

    template<typename PredicateFunc>
    int32 RemoveIf(PredicateFunc&& Predicate)
    {
        int32 RemovedCount = 0;

        const int32 SegmentCount = GetSafeSegmentCount();
        for (int32 SegmentIndex = 0; SegmentIndex < SegmentCount; ++SegmentIndex)
        {
            FSegment& Segment = GetSegmentByIndex(SegmentIndex);
            FWriteScopeLock WriteLock(Segment.SegmentLock);

            const int32 OldNum = Segment.Array.Num();
            Segment.Array.RemoveAll([&Predicate](const ElementType& Element)
            {
                return Predicate(Element);
            });
            RemovedCount += OldNum - Segment.Array.Num();
        }

        if (RemovedCount > 0)
        {
            ElementCount.fetch_sub(RemovedCount);
        }

        return RemovedCount;
    }
};

template<typename ElementType>
class TThreadSafeSetRW
{
    struct FSegment
    {
        TSet<ElementType> Set;
        mutable FRWLock SegmentLock;

        FSegment(int32 InitialCapacity = 1024)
        {
            Set.Reserve(InitialCapacity);
        }
    };

    TArray<FSegment> Segments;
    int32 MaxSegments;
    std::atomic<int32> ElementCount;
    mutable FCriticalSection InitSegmentsMutex;

    void EnsureSegmentsInitialized()
    {
        if (Segments.Num() > 0)
        {
            return;
        }

        FScopeLock ScopeLock(&InitSegmentsMutex);
        if (Segments.Num() > 0)
        {
            return;
        }

        const int32 SafeMaxSegments = FMath::Max(1, MaxSegments);
        MaxSegments = SafeMaxSegments;
        Segments.Reserve(SafeMaxSegments);
        for (int32 i = 0; i < SafeMaxSegments; ++i)
        {
            Segments.Emplace(1024);
        }
    }

    static FSegment& GetFallbackSegment()
    {
        static FSegment FallbackSegment(16);
        return FallbackSegment;
    }

    FORCEINLINE int32 HashElement(const ElementType& Element) const
    {
        const_cast<TThreadSafeSetRW*>(this)->EnsureSegmentsInitialized();

        uint32 Hash = GetTypeHash(Element);
        const int32 SegmentCount = FMath::Max(1, Segments.Num());
        return Hash % SegmentCount;
    }

    FSegment& GetSegment(const ElementType& Element)
    {
        EnsureSegmentsInitialized();

        if (Segments.Num() <= 0)
        {
            return GetFallbackSegment();
        }

        int32 SegmentIndex = HashElement(Element);
        return Segments[SegmentIndex];
    }

    const FSegment& GetSegmentConst(const ElementType& Element) const
    {
        const_cast<TThreadSafeSetRW*>(this)->EnsureSegmentsInitialized();

        if (Segments.Num() <= 0)
        {
            return GetFallbackSegment();
        }

        int32 SegmentIndex = HashElement(Element);
        return Segments[SegmentIndex];
    }

public:
    TThreadSafeSetRW(int32 InMaxSegments = 16)
        : MaxSegments(FMath::Max(1, InMaxSegments)), ElementCount(0)
    {
        Segments.Reserve(MaxSegments);
        for (int32 i = 0; i < MaxSegments; ++i)
        {
            Segments.Emplace(1024);
        }
    }

    void Add(const ElementType& Element)
    {
        FSegment& Segment = GetSegment(Element);
        FWriteScopeLock WriteLock(Segment.SegmentLock);
        bool bAlreadyExists = Segment.Set.Contains(Element);
        Segment.Set.Add(Element);
        if (!bAlreadyExists)
        {
            ElementCount.fetch_add(1);
        }
    }

    void Remove(const ElementType& Element)
    {
        FSegment& Segment = GetSegment(Element);
        FWriteScopeLock WriteLock(Segment.SegmentLock);
        if (Segment.Set.Remove(Element) > 0)
        {
            ElementCount.fetch_sub(1);
        }
    }

    int32 Num() const
    {
        return ElementCount.load();
    }

    bool Contains(const ElementType& Element) const
    {
        const FSegment& Segment = GetSegmentConst(Element);
        FReadScopeLock ReadLock(Segment.SegmentLock);
        return Segment.Set.Contains(Element);
    }

    template<typename Func>
    void ForEachRead(Func&& Lambda) const
    {
        for (const FSegment& Segment : Segments)
        {
            FReadScopeLock ReadLock(Segment.SegmentLock);
            for (const ElementType& Element : Segment.Set)
            {
                Lambda(Element);
            }
        }
    }

    // Method to get all elements as a TArray (thread-safe)
    TArray<ElementType> ToArray() const
    {
        TArray<ElementType> Result;
        for (const FSegment& Segment : Segments)
        {
            FReadScopeLock ReadLock(Segment.SegmentLock);
            for (const ElementType& Element : Segment.Set)
            {
                Result.Add(Element);
            }
        }
        return Result;
    }

    // Atomically drain all current elements and clear the set.
    // Elements added while draining a segment will be retained for the next drain.
    TArray<ElementType> DrainToArray()
    {
        TArray<ElementType> Result;
        int32 DrainedCount = 0;
        for (FSegment& Segment : Segments)
        {
            FWriteScopeLock WriteLock(Segment.SegmentLock);
            for (const ElementType& Element : Segment.Set)
            {
                Result.Add(Element);
            }
            DrainedCount += Segment.Set.Num();
            Segment.Set.Empty();
        }

        if (DrainedCount > 0)
        {
            ElementCount.fetch_sub(DrainedCount);
        }

        return Result;
    }

    // Iterator types and implementation
    using ConstIterator = typename TSet<ElementType>::TConstIterator;
    using Iterator = typename TSet<ElementType>::TIterator;

    // Begin and end methods for const iteration
    ConstIterator begin() const
    {
        TArray<ElementType> AllElements = ToArray();
        return ConstIterator(AllElements.GetData(), AllElements.GetData() + AllElements.Num());
    }

    ConstIterator end() const
    {
        TArray<ElementType> AllElements = ToArray();
        return ConstIterator(AllElements.GetData() + AllElements.Num(), AllElements.GetData() + AllElements.Num());
    }

    Iterator begin()
    {
        TArray<ElementType> AllElements = ToArray();
        return Iterator(AllElements.GetData(), AllElements.GetData() + AllElements.Num());
    }

    Iterator end()
    {
        TArray<ElementType> AllElements = ToArray();
        return Iterator(AllElements.GetData() + AllElements.Num(), AllElements.GetData() + AllElements.Num());
    }

    // Method to clear all elements
    void Empty()
    {
        for (FSegment& Segment : Segments)
        {
            FWriteScopeLock WriteLock(Segment.SegmentLock);
            Segment.Set.Empty();
        }
        ElementCount.store(0);
    }

    // Method to intersect with another set
    TArray<ElementType> Intersect(const TThreadSafeSetRW<ElementType>& OtherSet) const
    {
        TArray<ElementType> Result;
        ForEachRead([&](const ElementType& Element)
        {
            if (OtherSet.Contains(Element))
            {
                Result.Add(Element);
            }
        });
        return Result;
    }

    // Method to find and remove elements based on a predicate
    template<typename PredicateFunc>
    int32 RemoveIf(PredicateFunc&& Predicate)
    {
        int32 RemovedCount = 0;
        for (FSegment& Segment : Segments)
        {
            FWriteScopeLock WriteLock(Segment.SegmentLock);
            TArray<ElementType> ElementsToRemove;

            for (const ElementType& Element : Segment.Set)
            {
                if (Predicate(Element))
                {
                    ElementsToRemove.Add(Element);
                }
            }

            for (const ElementType& Element : ElementsToRemove)
            {
                Segment.Set.Remove(Element);
                RemovedCount++;
            }
        }

        if (RemovedCount > 0)
        {
            ElementCount.fetch_sub(RemovedCount);
        }

        return RemovedCount;
    }
};

FORCEINLINE uint32 GetTypeHash(const FObjUniqueIdVectorPair& Pair)
{
    return HashCombine(GetTypeHash(Pair.ObjUniqueId), GetTypeHash(Pair.Location));
}

struct REPMULTITHREADS_API FPlayerUniqueIdVectorPair
{
    // Default member initializers, matching FObjUniqueIdVectorPair's constructor above. Without them a
    // default-constructed instance has indeterminate members -- FVector_NetQuantize's own default ctor
    // does not initialize either. The single construction site passes all three explicitly, so this is
    // defensive rather than a live bug; NSDMIs keep the type an aggregate, so that site is unaffected.
    PLAYER_UNIQUE_TYPE PlayerUniqueId = 0;
    OBJECT_UNIQUE_TYPE ObjUniqueId = 0;
    FVector_NetQuantize Location = FVector_NetQuantize(FVector::ZeroVector);
};

/**
 * FUInt96 - A 96-bit unsigned integer implementation
 * Stores values in three 32-bit unsigned integers for efficient memory usage
 * Supports basic arithmetic and comparison operations
 */
struct REPMULTITHREADS_API FUInt96
{
private:
    uint32 Low;    // Least significant 32 bits
    uint32 Mid;    // Middle 32 bits
    uint32 High;   // Most significant 32 bits

public:
    // Default constructor, initializes to zero
    FORCEINLINE FUInt96() : Low(0), Mid(0), High(0) {}

    // Constructor from 3 uint32 components
    FORCEINLINE FUInt96(uint32 InHigh, uint32 InMid, uint32 InLow) : Low(InLow), Mid(InMid), High(InHigh) {}

    // Constructor from a 64-bit integer
    FORCEINLINE explicit FUInt96(uint64 Value) : Low(static_cast<uint32>(Value)), Mid(static_cast<uint32>(Value >> 32)), High(0) {}

    // Constructor from a 64-bit integer and a 32-bit integer (for high bits)
    FORCEINLINE FUInt96(uint64 LowValue, uint32 HighValue) :
        Low(static_cast<uint32>(LowValue)),
        Mid(static_cast<uint32>(LowValue >> 32)),
        High(HighValue) {}

    // Assignment from uint64
    FORCEINLINE FUInt96& operator=(const uint64 Value)
    {
        Low = static_cast<uint32>(Value);
        Mid = static_cast<uint32>(Value >> 32);
        High = 0;
        return *this;
    }

    // Get components
    FORCEINLINE uint32 GetLow() const { return Low; }
    FORCEINLINE uint32 GetMid() const { return Mid; }
    FORCEINLINE uint32 GetHigh() const { return High; }

    // Set components
    FORCEINLINE void SetLow(uint32 Value) { Low = Value; }
    FORCEINLINE void SetMid(uint32 Value) { Mid = Value; }
    FORCEINLINE void SetHigh(uint32 Value) { High = Value; }

    // Convert to uint64 (may lose data if High != 0)
    FORCEINLINE explicit operator uint64() const
    {
        return (static_cast<uint64>(Mid) << 32) | Low;
    }

    // Get the full 96-bit value as a pair of uint64 (low 64 bits) and uint32 (high 32 bits)
    FORCEINLINE void GetFullValue(uint64& OutLowValue, uint32& OutHighValue) const
    {
        OutLowValue = (static_cast<uint64>(Mid) << 32) | Low;
        OutHighValue = High;
    }

    // Addition
    FORCEINLINE FUInt96 operator+(const FUInt96& Other) const
    {
        FUInt96 Result;
        uint64 TempLow = static_cast<uint64>(Low) + Other.Low;
        Result.Low = static_cast<uint32>(TempLow);

        uint64 TempMid = static_cast<uint64>(Mid) + Other.Mid + (TempLow >> 32);
        Result.Mid = static_cast<uint32>(TempMid);

        Result.High = High + Other.High + static_cast<uint32>(TempMid >> 32);

        return Result;
    }

    // Subtraction (without underflow checking)
    FORCEINLINE FUInt96 operator-(const FUInt96& Other) const
    {
        FUInt96 Result;
        uint64 TempLow = static_cast<uint64>(Low) - Other.Low;
        bool Borrow = (TempLow >> 32) & 1;
        Result.Low = static_cast<uint32>(TempLow);

        uint64 TempMid = static_cast<uint64>(Mid) - Other.Mid - (Borrow ? 1 : 0);
        Borrow = (TempMid >> 32) & 1;
        Result.Mid = static_cast<uint32>(TempMid);

        Result.High = High - Other.High - (Borrow ? 1 : 0);

        return Result;
    }

    // Equality comparison
    FORCEINLINE bool operator==(const FUInt96& Other) const
    {
        return Low == Other.Low && Mid == Other.Mid && High == Other.High;
    }

    // Inequality comparison
    FORCEINLINE bool operator!=(const FUInt96& Other) const
    {
        return !(*this == Other);
    }

    // Less than comparison
    FORCEINLINE bool operator<(const FUInt96& Other) const
    {
        if (High < Other.High) return true;
        if (High > Other.High) return false;
        if (Mid < Other.Mid) return true;
        if (Mid > Other.Mid) return false;
        return Low < Other.Low;
    }

    // Greater than comparison
    FORCEINLINE bool operator>(const FUInt96& Other) const
    {
        if (High > Other.High) return true;
        if (High < Other.High) return false;
        if (Mid > Other.Mid) return true;
        if (Mid < Other.Mid) return false;
        return Low > Other.Low;
    }

    // Less than or equal comparison
    FORCEINLINE bool operator<=(const FUInt96& Other) const
    {
        return !(*this > Other);
    }

    // Greater than or equal comparison
    FORCEINLINE bool operator>=(const FUInt96& Other) const
    {
        return !(*this < Other);
    }

    // Left shift
    FORCEINLINE FUInt96 operator<<(int32 Shift) const
    {
        // Handle special cases
        if (Shift <= 0) return *this;
        if (Shift >= 96) return FUInt96(0, 0, 0);

        FUInt96 Result;
        if (Shift >= 64)
        {
            Result.Low = 0;
            Result.Mid = 0;
            Result.High = Low << (Shift - 64);
            return Result;
        }
        else if (Shift >= 32)
        {
            Result.Low = 0;
            Result.Mid = Low << (Shift - 32);
            Result.High = (Mid << (Shift - 32)) | (Low >> (64 - Shift));
            return Result;
        }
        else
        {
            Result.Low = Low << Shift;
            Result.Mid = (Mid << Shift) | (Low >> (32 - Shift));
            Result.High = (High << Shift) | (Mid >> (32 - Shift));
            return Result;
        }
    }

    // Right shift
    FORCEINLINE FUInt96 operator>>(int32 Shift) const
    {
        // Handle special cases
        if (Shift <= 0) return *this;
        if (Shift >= 96) return FUInt96(0, 0, 0);

        FUInt96 Result;
        if (Shift >= 64)
        {
            Result.Low = High >> (Shift - 64);
            Result.Mid = 0;
            Result.High = 0;
            return Result;
        }
        else if (Shift >= 32)
        {
            Result.Low = (Mid >> (Shift - 32)) | (High << (96 - Shift));
            Result.Mid = High >> (Shift - 32);
            Result.High = 0;
            return Result;
        }
        else
        {
            Result.Low = (Low >> Shift) | (Mid << (32 - Shift));
            Result.Mid = (Mid >> Shift) | (High << (32 - Shift));
            Result.High = High >> Shift;
            return Result;
        }
    }

    // Bitwise AND
    FORCEINLINE FUInt96 operator&(const FUInt96& Other) const
    {
        return FUInt96(High & Other.High, Mid & Other.Mid, Low & Other.Low);
    }

    // Bitwise OR
    FORCEINLINE FUInt96 operator|(const FUInt96& Other) const
    {
        return FUInt96(High | Other.High, Mid | Other.Mid, Low | Other.Low);
    }

    // Bitwise XOR
    FORCEINLINE FUInt96 operator^(const FUInt96& Other) const
    {
        return FUInt96(High ^ Other.High, Mid ^ Other.Mid, Low ^ Other.Low);
    }

    // Bitwise NOT
    FORCEINLINE FUInt96 operator~() const
    {
        return FUInt96(~High, ~Mid, ~Low);
    }

    // Convert to string (hex format)
    FString ToString() const
    {
        return FString::Printf(TEXT("%08X%08X%08X"), High, Mid, Low);
    }

    // Zero check
    FORCEINLINE bool IsZero() const
    {
        return High == 0 && Mid == 0 && Low == 0;
    }

    // Hash function for use in containers
    friend uint32 GetTypeHash(const FUInt96& Value)
    {
        return Value.High ^ Value.Mid ^ Value.Low;
    }
};

// A player/object relevancy update may originate from authenticated client input and then wait in
// the process-wide batch while a same-id primary connection is replaced. Client-originated entries
// carry the exact route that authorized them; zero route fields denote server-authoritative work
// that intentionally applies to the current session when drained.
struct FTsRepPlayerObjRelevancyRoute
{
	FUInt96 RelevancyKey;
	uint64 EndpointGeneration = 0;
	uint64 PrimarySessionToken = 0;

	FORCEINLINE bool operator==(const FTsRepPlayerObjRelevancyRoute& Other) const
	{
		return RelevancyKey == Other.RelevancyKey &&
			EndpointGeneration == Other.EndpointGeneration &&
			PrimarySessionToken == Other.PrimarySessionToken;
	}

	friend uint32 GetTypeHash(const FTsRepPlayerObjRelevancyRoute& Value)
	{
		return HashCombine(
			HashCombine(GetTypeHash(Value.RelevancyKey), GetTypeHash(Value.EndpointGeneration)),
			GetTypeHash(Value.PrimarySessionToken));
	}
};



/**
 * Task class for condition-based tasks that wait until a condition is met before executing.
 * Conditions are evaluated by the replication task manager.
 */
class FConditionTask
{
public:
    /** Function that checks if the condition is met */
    TFunction<bool()> ConditionFunc;

    /** Function to execute when condition is met */
    TFunction<void()> ExecuteFunc;

    /** Function to execute when maximum retries are reached (optional) */
    TFunction<void()> MaxTriesReachedFunc;

    /**
     * Optional early-abort predicate. Evaluated after the condition (so a newly ready task still runs),
     * but before retry/max-count handling. If it returns true, the task gives up immediately and runs
     * MaxTriesReachedFunc without waiting for MaxTryCount. Lets a retry use a time/load-aware deadline
     * instead of a pure frame budget - e.g. the obj-specific-data retry keeps going while the world
     * is still async-loading (the actor's spawn
     * is gated behind asset streaming) and only aborts once loading is idle AND a wall-clock budget
     * has elapsed. Null = no early abort (pure MaxTryCount behavior, unchanged for all other callers).
     */
    TFunction<bool()> ShouldAbortFunc;

    /** Priority for the task in the smooth queue */
    int32 Priority;

    /** Current try count */
    int32 CurrentTryCount;

    /** Maximum number of tries before abandoning */
    int32 MaxTryCount;

    /**
     * Wall-clock spacing between tries, in seconds. Negative = disabled (the task evaluates its
     * condition every Tick, unchanged for every existing frame-budget caller). When >= 0, DoTask
     * throttles: it only consumes a try (and evaluates the condition) once per TryIntervalSeconds,
     * re-enqueuing without doing work in between. This turns a frame-count budget into a rate-
     * limited budget that is FPS-independent: e.g. (seconds=10, count=10) sets a 1-second interval,
     * so 10 tries are spread evenly across ~10 seconds (one per second) regardless of framerate.
     * The first try is immediate (LastTryTimeSeconds starts at 0). Preserved across the per-retry
     * re-create exactly like ShouldAbortFunc. Per-tick cost is one FPlatformTime::Seconds() call +
     * one compare, paid ONLY when this field is non-negative; non-throttled tasks skip it entirely.
     */
    double TryIntervalSeconds = -1.0;

    /**
     * FPlatformTime::Seconds() timestamp of the last REAL try (one that consumed a try-count slot),
     * or 0.0 if no try has happened yet (sentinel that makes the first try immediate). Only read
     * when TryIntervalSeconds >= 0. Preserved across the per-retry re-create.
     */
    double LastTryTimeSeconds = 0.0;

    /**
     * Absolute wall-clock give-up time as a FPlatformTime::Seconds() timestamp. Negative = disabled
     * (give-up is governed solely by MaxTryCount / ShouldAbortFunc). When >= 0, DoTask gives up once
     * the current time reaches this deadline, independent of frame count - so a 10s budget is 10s at
     * any FPS, unlike the int32 MaxTryCount overload. Used by the deadline-based AddConditionTask
     * overload (seconds-only); orthogonal to TryIntervalSeconds (a task can have a deadline, a
     * throttle, both, or neither). Per-tick cost: one FPlatformTime::Seconds() call + one compare,
     * paid ONLY when this field is non-negative. Preserved across the per-retry re-create.
     */
    double DeadlineSeconds = -1.0;

    /**
     * GFrameCounter value from which this task is allowed to run. 0 = no frame gate (run on the
     * next drain). Set by AddDelayTask so its InDelayFrames argument actually delays the task:
     * before this existed, InDelayFrames was passed into MaxTryCount, which DoTask only reads on
     * the retry path -- and a delay task's condition is a constant `true`, so it always executed on
     * the very first drain. Every "delayed" task therefore ran one drain after submission and the
     * intended coalescing windows (e.g. the 30-frame neighbourhood-broadcast window) never existed.
     *
     * AddDelayTask maps InDelayFrames to (GFrameCounter + InDelayFrames). A zero-frame task may run
     * in the first drain that sees it; a positive delay cannot run until that many frame-counter
     * increments have elapsed. Preserved across the per-retry re-create.
     */
    uint64 ReadyFrame = 0;

    /** Submission frame and requested delay, retained for timing validation stats. */
    uint64 SubmittedFrame = 0;
    int32 RequestedDelayFrames = 0;
    bool bIsDelayTask = false;

    /** Unique identifier for this task */
    uint64 TaskID;

#if !UE_BUILD_SHIPPING
    /** Debug name for the task */
    FString DebugName;
#endif

private:
    /** Static counter for generating unique task IDs */
    static std::atomic<uint64> NextTaskID;

    /**
     * Re-create this task for the next retry, moving all state (ConditionFunc/ExecuteFunc/
     * MaxTriesReachedFunc/ShouldAbortFunc, plus the preserved invariants: TaskID, CurrentTryCount,
     * TryIntervalSeconds, LastTryTimeSeconds, DeadlineSeconds) into a fresh FConditionTask and enqueueing it.
     * The caller then returns false from DoTask so the manager deletes this (now moved-from)
     * instance. Centralizes the retry re-create so the throttle-skip path and the normal retry
     * path stay identical. Game-thread only.
     */
    FConditionTask* RecreateForRetry();

public:
    /**
     * Constructor
     * @param InConditionFunc - Function that returns true when the condition is met
     * @param InExecuteFunc - Function to execute when condition is met
     * @param InMaxTryCount - Maximum number of tries before abandoning
     * @param InMaxTriesReachedFunc - Function to call if maximum tries are reached (optional)
     * @param InPriority - Priority in smooth task queue
     */
    FConditionTask(
        TFunction<bool()>&& InConditionFunc,
        TFunction<void()>&& InExecuteFunc,
        int32 InMaxTryCount = MAX_int32,
        TFunction<void()>&& InMaxTriesReachedFunc = nullptr,
        int32 InPriority = 0
#if !UE_BUILD_SHIPPING
        , const FString& InDebugName = TEXT("ConditionTask")
#endif
    )
        : ConditionFunc(MoveTemp(InConditionFunc))
        , ExecuteFunc(MoveTemp(InExecuteFunc))
        , MaxTriesReachedFunc(MoveTemp(InMaxTriesReachedFunc))
        , Priority(InPriority)
        , CurrentTryCount(0)
        , MaxTryCount(InMaxTryCount)
        , TaskID(NextTaskID.fetch_add(1))
#if !UE_BUILD_SHIPPING
        , DebugName(InDebugName)
#endif
    {
    }

    /** Execute the task. Returns true if task completed, false if it will retry */
    bool DoTask();

    /**
     * Pooled allocation. FConditionTask is constructed at very high frequency (every AddDelayTask
     * and every retry) but is a fixed-size leaf type, so its raw blocks are recycled through a
     * capped, lock-guarded free list instead of hitting the global heap each time. Relies on
     * FConditionTask never being subclassed (no virtual destructor) so every block is the same size.
     */
    void* operator new(size_t Size);
    void operator delete(void* Ptr);

    /** Internal constructor that preserves try count and task ID */
    FConditionTask(
        TFunction<bool()>&& InConditionFunc,
        TFunction<void()>&& InExecuteFunc,
        int32 InMaxTryCount,
        TFunction<void()>&& InMaxTriesReachedFunc,
        int32 InPriority,
#if !UE_BUILD_SHIPPING
        const FString& InDebugName,
#endif
        int32 InCurrentTryCount,
        uint64 InTaskID
    )
        : ConditionFunc(MoveTemp(InConditionFunc))
        , ExecuteFunc(MoveTemp(InExecuteFunc))
        , MaxTriesReachedFunc(MoveTemp(InMaxTriesReachedFunc))
        , Priority(InPriority)
        , CurrentTryCount(InCurrentTryCount)
        , MaxTryCount(InMaxTryCount)
        , TaskID(InTaskID)
#if !UE_BUILD_SHIPPING
        , DebugName(InDebugName)
#endif
    {
    }

    /** Internal constructor that preserves try count */
    FConditionTask(
        TFunction<bool()>&& InConditionFunc,
        TFunction<void()>&& InExecuteFunc,
        int32 InMaxTryCount,
        TFunction<void()>&& InMaxTriesReachedFunc,
        int32 InPriority,
#if !UE_BUILD_SHIPPING
        const FString& InDebugName,
#endif
        int32 InCurrentTryCount
    )
        : ConditionFunc(MoveTemp(InConditionFunc))
        , ExecuteFunc(MoveTemp(InExecuteFunc))
        , MaxTriesReachedFunc(MoveTemp(InMaxTriesReachedFunc))
        , Priority(InPriority)
        , CurrentTryCount(InCurrentTryCount)
        , MaxTryCount(InMaxTryCount)
        , TaskID(NextTaskID.fetch_add(1))
#if !UE_BUILD_SHIPPING
        , DebugName(InDebugName)
#endif
    {
    }
};


/**
 * Optional caller-owned counters for EnsurePlayerActorRelevancy.
 *
 * The ProcessActors stats-enabled specialization passes storage and flushes it once per actor
 * batch. The stats-off specialization passes nullptr, so the hot ensure path does not enqueue a
 * stats message (or mutate diagnostics-only counters) for every actor/player pair.
 */
struct FTsRepRelevancyEnsureCounters
{
	int32 Calls = 0;
	int32 ActorDispatches = 0;
	int32 ActorAlreadyActiveSkips = 0;
	int32 ComponentScans = 0;
	int32 StableComponentScansSkipped = 0;
	int32 ComponentDispatches = 0;
	int32 ComponentAlreadyActiveSkips = 0;
};

/**
 * Game-thread diagnostic mirror of the authoritative packet id owned by the Main replication
 * thread. Route identity and a process-wide serial prevent delayed tasks from publishing data for
 * a disconnected/replaced endpoint or undoing a newer reset.
 */
struct REPMULTITHREADS_API FTsRepPacketIdMirrorUpdate
{
	PLAYER_UNIQUE_TYPE PlayerUniqueId = 0;
	uint16 PacketId = 0;
	uint64 EndpointGeneration = 0;
	uint64 PrimarySessionToken = 0;
	uint64 Serial = 0;
	uint64 Epoch = 0;
};

enum class ETsRepPacketIdMirrorDecision : uint8
{
	Apply,
	EpochStale,
	RouteStale,
	SerialStale,
};

/** Process-wide ordering/lifetime state shared by worker producers and game-thread consumers. */
struct REPMULTITHREADS_API FTsRepPacketIdMirror
{
	static uint64 AllocateSerial();
	static uint64 GetEpoch();
	static void InvalidateEpoch();
	static FORCEINLINE bool ShouldPublishFreshPacketId(
		PLAYER_UNIQUE_TYPE InPlayerUniqueId,
		uint16 InPacketId,
		bool bInIsResend)
	{
		return InPlayerUniqueId != REPLAY_CLIENT_UNIQUE_ID && InPacketId > 0 && !bInIsResend;
	}
	static ETsRepPacketIdMirrorDecision ClassifyUpdate(
		const FTsRepPacketIdMirrorUpdate* InExisting,
		const FTsRepPacketIdMirrorUpdate& InUpdate,
		uint64 InCurrentEpoch,
		bool bInRouteActive);
	static ETsRepPacketIdMirrorDecision ClassifyReset(
		const FTsRepPacketIdMirrorUpdate* InExisting,
		const FTsRepPacketIdMirrorUpdate& InReset,
		uint64 InCurrentEpoch,
		bool bInRouteActive);
	static bool IsReadable(
		const FTsRepPacketIdMirrorUpdate& InUpdate,
		uint64 InCurrentEpoch,
		bool bInRouteActive);
	static FORCEINLINE bool ShouldRetainResetTombstone(const bool bInRouteActive)
	{
		return bInRouteActive;
	}
};

struct REPMULTITHREADS_API FTsRepInstance
{
	~FTsRepInstance();
private:
	// uint16 DoGetPacketId(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
    const TSet<TWeakObjectPtr<>>& GetTsInterfaceByOwnerActor(AActor* InActor) const;
public:
    // Network Operations
    int32 SendDividedPacketToClient(
        uint64 InPlayerUniqueId,
        const void* InData,
        SIZE_T InDataSize,
        uint16 InDividedPacketsID,
        uint64 InWireSessionId, uint8 InPriority = 10);
    void ResetPacketId(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
    void ResetPacketIdInGameThread(PLAYER_UNIQUE_TYPE InPlayerUniqueId,
        uint64 InEndpointGeneration, uint64 InPrimarySessionToken, uint64 InSerial, uint64 InEpoch);
    // void DoResetPacketId(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
    uint16 GeneratePacketId(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
    void ApplyPacketIdMirrorBatchInGameThread(TArray<FTsRepPacketIdMirrorUpdate>&& InUpdates);
    uint16 GenerateDividedPacketId(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
    // Mirrors the client's CachedLastDividedPacketID reset on Hello (ClientResponseHelloToServer).
    // Safe to call from any thread (UndoHandshake fans out to all rep threads); the actual
    // PlayerDividedPacketIds mutation is deferred and only ever applied on the single thread that
    // owns GenerateDividedPacketId (enforced there by IS_IN_SAME_THREAD).
    void RequestDividedPacketIdReset(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
    // Drops a pending reset request for a player that is being fully removed (RemoveClientConnection),
    // so PendingDividedPacketIdResets does not accumulate an entry for a player who never sends
    // another divided packet.
    void CancelDividedPacketIdReset(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
    uint16 GetPacketId(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
    // uint16 GetPacketIdInGameThread(PLAYER_UNIQUE_TYPE InPlayerUniqueId);
    /*TMap<PLAYER_UNIQUE_TYPE, uint16>& GetPlayerPacketIds()
    {
        check(!IsInGameThread());
        return PlayerPacketIds;
    }*/
	TMap<PLAYER_UNIQUE_TYPE, uint16>& GetPlayerDividedPacketIds()
	{
		check(!IsInGameThread());
		return PlayerDividedPacketIds;
	}
    uint16 GetPlayerDividedPacketId(PLAYER_UNIQUE_TYPE InPlayerUniqueId)
    {
        check(!IsInGameThread());
        if (PlayerDividedPacketIds.Contains(InPlayerUniqueId))
        {
            return PlayerDividedPacketIds[InPlayerUniqueId];
        }
        return 0;
    }
    // Object Management
    void PrevAddTsRepObj(UObject* InObj);
    void PostRemoveTsRepObj(UObject* InObj);
    bool IsTsRepObj(AActor* InActor) const;
    TWeakObjectPtr<UObject> GetTsRepObjectByUniqueId(OBJECT_UNIQUE_TYPE InObjUniqueId) const;

    // Archive and GUID Management
    FTsRepArchive* GlobalRepArchive();
    FTsRepArchive* SharedPrivateRepArchive();
    FTsRepNetGUID* ClientTsRepNetGUID();

    // Game Thread Operations
    //void TickGameThread(IGameNetDriverInterface* InNetDriver);
    bool ClientExecReceivedObjSpecificData(EServerRawDataType RawDataType, uint16 InPacketID, TArray<uint8> InBuffer, int32 RawDataSize, uint16 FromDSPort, const FNetworkGUID&, int32 InTryCount, const FString& DebugInfo, uint32 ExpectedClientSessionGeneration, bool bReplay, FString* OutResolvedObjName = nullptr, uint64 ExpectedWireSessionId = 0);

    // RepMovement
    bool SaveRepMovement(AActor* InActor, const FVector& InLocation, bool bForceUpdate = false);

    FTsRepDividedPacketManager TsRepDividedPacketManager;

    template<class T>
    void PushGlobal(const FString& InKey, const T& InValue);

    template<class T>
    void PushPrivate(uint64 InPlayerUniqueId, const FString& InKey, const T& InValue);

    template<class T>
    void Push(UObject* InObj, const FString& InKey, const T& InValue);

    void RegisterActor(class UGameNetDriver* InNetDriver, AActor* InActor);

    void SavePlayerActorRelevancy(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, AActor* InActor, bool bForceNewlyAdded);

    /**
     * Idempotent form for the per-frame recently-relevant path. Already-active actor/player pairs
     * are not submitted again. Components are still discovered whenever the owner's registration
     * revision changes, so a component added at runtime is submitted exactly once.
     *
     * Do not use this for explicit recovery/resend or channel-creation paths; those require the
     * unconditional SavePlayerActorRelevancy contract.
     */
    void EnsurePlayerActorRelevancy(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, AActor* InActor,
        FTsRepRelevancyEnsureCounters* OutCounters = nullptr);


	void RemovePlayerObjRelevancy(class UGameNetConnection* InConnection, AActor* InActor);

    void RemovePlayerObjRelevancy(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, OBJECT_UNIQUE_TYPE InObjUniqueId);

    /** Clears game-thread-only relevancy membership/revision caches for a disconnected player. */
    void ClearPlayerRelevancyTracking(const PLAYER_UNIQUE_TYPE InPlayerUniqueId);

    /**
     * Returns the set of ObjUniqueIds that have active relevancy for the given player.
     * Returns nullptr if the player has no active relevancies.
     * Use this for batch operations to avoid repeated outer TMap lookups per object.
     */
    const TSet<OBJECT_UNIQUE_TYPE>* GetActivePlayerObjRelevancies(const PLAYER_UNIQUE_TYPE InPlayerUniqueId) const;

    bool SendTo(FSocket* InSocket, const uint8* Data, int32 Count, int32& BytesSent, const FInternetAddr& Destination, bool bWithWatermark = false);

    void Clear();
private:
    void SavePlayerActorRelevancyInternal(const PLAYER_UNIQUE_TYPE InPlayerUniqueId, AActor* InActor,
        bool bForceNewlyAdded, TsRepRelevancySavePolicy::EMode Mode,
        FTsRepRelevancyEnsureCounters* OutCounters);

    // Tracks player-object pairs that have active relevancy (game thread only).
    // Used to skip redundant SaveRepMovement/RemovePlayerObjRelevancy when the pair
    // was never added via SavePlayerActorRelevancy or already removed.
    // Nested map: PlayerUniqueId -> Set of ObjUniqueIds (avoids expensive FUInt96 hashing)
    TMap<PLAYER_UNIQUE_TYPE, TSet<OBJECT_UNIQUE_TYPE>> ActivePlayerObjRelevancies;

    // Last owner-component registration revision observed for each active player/actor pair. This
    // lets EnsurePlayerActorRelevancy avoid walking an unchanged component set on every frame while
    // retaining dynamic component discovery. Removal clears the pair snapshot before re-entry.
    TMap<PLAYER_UNIQUE_TYPE, TMap<OBJECT_UNIQUE_TYPE, uint64>> PlayerActorComponentRevisions;

    // Game-thread-only generation of TsInterfaceLookUpMap owner-set mutations. The global counter
    // prevents an actor UniqueID reused later in the process from accidentally matching a stale
    // per-player snapshot.
    TMap<OBJECT_UNIQUE_TYPE, uint64> OwnerComponentRevisions;
    uint64 OwnerComponentRevisionCounter = 0;

    // Game-thread-only diagnostic mirror. The authoritative packet id remains in the Main
    // replication thread's FServerBroadcastClientsData.
	TMap<PLAYER_UNIQUE_TYPE, FTsRepPacketIdMirrorUpdate> PlayerPacketIds;
    // Only accessed on the Connection thread (Main TsRepThread).
    TMap<PLAYER_UNIQUE_TYPE, uint16> PlayerDividedPacketIds;

    // Cross-thread request queue for RequestDividedPacketIdReset: UndoHandshake fans out to every rep
    // thread, but PlayerDividedPacketIds may only be touched by the thread that calls
    // GenerateDividedPacketId. Requests are staged here and consumed there.
    FCriticalSection DividedPacketIdResetLock;
    TSet<PLAYER_UNIQUE_TYPE> PendingDividedPacketIdResets;

    TMap<OBJECT_UNIQUE_TYPE, TSet<TWeakObjectPtr<>>> TsInterfaceLookUpMap;
    TMap<OBJECT_UNIQUE_TYPE, TWeakObjectPtr<UObject>> TsRepObjectLookUpMap;
    //TArray<FClientSideObjData*> ObjDataListPendingToResolved;
    FTsRepArchive ObjFreeTsRepArchive;
    FTsRepArchive PrivateTsRepArchive;
    FTsRepNetGUID TsRepNetGUID;
};

// Structure for storing RPC data pending acknowledgment, and the tracker that
// owns the reliable client->server RPC ack/resend state machine, live in
// TsRepReliableRpcTracker.h (included at the top of this file).

struct FBPRepPropertiesData
{
    FString Key;
    ELifetimeCondition Lifetime;
    bool bNeedCompare;

    bool operator==(const FBPRepPropertiesData& Other) const
    {
        return Key == Other.Key && Lifetime == Other.Lifetime && bNeedCompare == Other.bNeedCompare;
    }
};

struct FTsRepEndpointLifecycleState
{
	uint64 Generation = 0;
	uint64 PrimarySessionToken = 0;
	// Authenticated endpoint admission nonce copied into every live S2C packet for this exact route.
	uint64 WireSessionId = 0;
	bool bRouteActive = false;
	// One-based within a primary session. A generation-zero targeted RPC may be promoted only into
	// ordinal one; once the same primary rebinds, delayed pre-route work is permanently stale.
	uint64 PrimaryRouteOrdinal = 0;
	// Player-wide/deep teardown is authorized by this primary token. The exact local-route tombstone
	// remains usable after a successor registers, but deep cleanup is revoked as soon as LatestToken
	// no longer equals this value.
	uint64 CleanupPrimarySessionToken = 0;
	// A game-thread RPC that acquired this exact route may finish without holding the
	// lifecycle mutex through arbitrary gameplay. A replacement closes admission first
	// and waits asynchronously for these permits before publishing the successor.
	uint32 InFlightRPCDispatches = 0;
	bool bRPCDispatchQuiescing = false;
};

class REPMULTITHREADS_API FTsRepCache
{
public:
	enum class ERPCPublicationGate : uint8 { Rejected, Ready, Deferred };

	bool TryBeginRPCDispatch(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		uint64 LatestToken = 0;
		uint64 ActiveToken = 0;
		if (!EndpointGeneration || !PrimarySessionToken ||
			!LatestEndpointGenerations.Find(PlayerUniqueId, State) ||
			State.Generation != EndpointGeneration ||
			State.PrimarySessionToken != PrimarySessionToken ||
			!State.bRouteActive || State.bRPCDispatchQuiescing ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) ||
			LatestToken != PrimarySessionToken ||
			!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActiveToken) ||
			ActiveToken != PrimarySessionToken ||
			State.InFlightRPCDispatches == MAX_uint32)
		{
			return false;
		}
		++State.InFlightRPCDispatches;
		LatestEndpointGenerations.Add(PlayerUniqueId, State);
		return true;
	}

	// Return true when the last permit drains a quiescing route. The owning rep
	// thread polls its bounded continuation table on the next receive tick.
	bool EndRPCDispatch(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		if (!LatestEndpointGenerations.Find(PlayerUniqueId, State) ||
			State.Generation != EndpointGeneration ||
			State.PrimarySessionToken != PrimarySessionToken ||
			State.InFlightRPCDispatches == 0)
		{
			return false;
		}
		--State.InFlightRPCDispatches;
		LatestEndpointGenerations.Add(PlayerUniqueId, State);
		return State.InFlightRPCDispatches == 0 && State.bRPCDispatchQuiescing;
	}

	// Atomically stop admitting old-route RPCs before testing the permit count.
	// The caller retains the candidate proof on Deferred and retries publication
	// on its owning rep thread after the last permit is released; it must not wait.
	ERPCPublicationGate PrepareEndpointRoutePublication(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken,
		const uint64 EndpointGeneration,
		const uint64 ExpectedPreviousGeneration = 0,
		const uint64 ExpectedPreviousPrimarySessionToken = 0)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 LatestToken = 0;
		uint64 ActiveToken = 0;
		FTsRepEndpointLifecycleState State;
		if (!PlayerUniqueId || !PrimarySessionToken || !EndpointGeneration ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) ||
			LatestToken != PrimarySessionToken ||
			!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActiveToken) ||
			ActiveToken != PrimarySessionToken)
		{
			return ERPCPublicationGate::Rejected;
		}
		if (!LatestEndpointGenerations.Find(PlayerUniqueId, State))
		{
			return ExpectedPreviousGeneration == 0
				? ERPCPublicationGate::Ready : ERPCPublicationGate::Rejected;
		}
		// A retained proof may only replace the route that it quiesced. Explicit
		// removal or primary cleanup must not let an old proof resurrect a route.
		if (ExpectedPreviousGeneration != 0 &&
			(State.Generation != ExpectedPreviousGeneration ||
			 State.PrimarySessionToken != ExpectedPreviousPrimarySessionToken ||
			 !State.bRouteActive))
		{
			return ERPCPublicationGate::Rejected;
		}
		if (EndpointGeneration <= State.Generation)
		{
			return ERPCPublicationGate::Rejected;
		}
		State.bRPCDispatchQuiescing = true;
		LatestEndpointGenerations.Add(PlayerUniqueId, State);
		return State.InFlightRPCDispatches == 0
			? ERPCPublicationGate::Ready : ERPCPublicationGate::Deferred;
	}

	void CancelEndpointRoutePublication(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		if (LatestEndpointGenerations.Find(PlayerUniqueId, State) &&
			State.Generation == EndpointGeneration &&
			State.PrimarySessionToken == PrimarySessionToken && State.bRouteActive)
		{
			State.bRPCDispatchQuiescing = false;
			LatestEndpointGenerations.Add(PlayerUniqueId, State);
		}
	}

    void Clear();
	void RegisterObjectLocationLifetime(OBJECT_UNIQUE_TYPE ObjectId);
	void RetireObjectLocationLifetime(OBJECT_UNIQUE_TYPE ObjectId);
	void RemoveRetiredObjectLocation(OBJECT_UNIQUE_TYPE ObjectId);
	FTsRepObjectLocationLifetime CaptureObjectLocationLifetime(OBJECT_UNIQUE_TYPE ObjectId) const;
	bool TrySaveObjectLocation(OBJECT_UNIQUE_TYPE ObjectId,
		const FTsRepObjectLocationLifetime& Lifetime, const FVector_NetQuantize& Location,
		const TSet<OBJECT_UNIQUE_TYPE>& ComponentIds = {});
	void ResetObjectLocationLifetimes();
	void ResetConnectionLifecycleState()
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		NetConnectionsLocalPlayerIds.Empty();
		LatestNetConnectionSessionTokens.Empty();
		ActiveEndpointBootstrapSecrets.Empty();
		LatestEndpointGenerations.Empty();
		FWriteScopeLock EndpointLock(PrimaryEndpointLock);
		ActivePrimaryEndpoints.Empty();
		RecentPrimaryEndpoints.Empty();
		RecentPrimaryEndpointRing.Empty();
		RecentPrimaryEndpointRingNext = 0;
		RecentPrimaryEndpointSequence = 0;
	}

	bool RegisterPrimarySession(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken,
		const FGuid& EndpointBootstrapSecret,
		const FTsRepEndpointKey* PrimaryEndpoint = nullptr)
	{
		if (PlayerUniqueId == 0 || PrimarySessionToken == 0 ||
			!EndpointBootstrapSecret.IsValid() ||
			(PrimaryEndpoint && !PrimaryEndpoint->IsValid(true)))
		{
			return false;
		}
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 LatestToken = 0;
		if (LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) &&
			PrimarySessionToken <= LatestToken)
		{
			return false;
		}
		// A same-ID successor must not become authoritative while gameplay is
		// executing under a permit for its predecessor. Production allocates a
		// fresh PlayerId per primary, so rejecting this exceptional overlap is safe.
		FTsRepEndpointLifecycleState ExistingRoute;
		if (LatestEndpointGenerations.Find(PlayerUniqueId, ExistingRoute) &&
			ExistingRoute.InFlightRPCDispatches != 0)
		{
			return false;
		}
		NetConnectionsLocalPlayerIds.Add(PlayerUniqueId, PrimarySessionToken);
		LatestNetConnectionSessionTokens.Add(PlayerUniqueId, PrimarySessionToken);
		ActiveEndpointBootstrapSecrets.Add(PlayerUniqueId, EndpointBootstrapSecret);
		// Capture the primary peer while the connection is on the game thread. Diagnostic
		// callers on rep threads must never dereference a UNetConnection to recover it.
		{
			FWriteScopeLock EndpointLock(PrimaryEndpointLock);
			RecentPrimaryEndpoints.Remove(PlayerUniqueId);
			if (PrimaryEndpoint)
			{
				ActivePrimaryEndpoints.Add(PlayerUniqueId,
					FPrimaryEndpointSnapshot{ PrimarySessionToken, *PrimaryEndpoint });
			}
			else
			{
				ActivePrimaryEndpoints.Remove(PlayerUniqueId);
			}
		}
		return true;
	}

	// The previous PlayerId layout encoded this primary endpoint. V3 IDs are opaque, so
	// diagnostic code looks up a value snapshot instead. Recently retired snapshots let
	// queued disconnect diagnostics still identify the peer without retaining them forever.
	// This takes only PrimaryEndpointLock: some callers already hold ConnectionLifecycleMutex.
	bool TryGetPrimaryEndpointForDiagnostics(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId, FTsRepEndpointKey& OutEndpoint) const
	{
		OutEndpoint = FTsRepEndpointKey();
		FReadScopeLock EndpointLock(PrimaryEndpointLock);
		if (const FPrimaryEndpointSnapshot* Active = ActivePrimaryEndpoints.Find(PlayerUniqueId))
		{
			OutEndpoint = Active->Endpoint;
			return true;
		}
		if (const FRecentPrimaryEndpointSnapshot* Recent = RecentPrimaryEndpoints.Find(PlayerUniqueId))
		{
			OutEndpoint = Recent->Endpoint;
			return true;
		}
		return false;
	}

	bool ValidateEndpointBootstrapSecret(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken,
		const FGuid& EndpointBootstrapSecret) const
	{
		if (PlayerUniqueId == 0 || PrimarySessionToken == 0 ||
			!EndpointBootstrapSecret.IsValid())
		{
			return false;
		}
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 ActiveToken = 0;
		uint64 LatestToken = 0;
		FGuid ActiveSecret;
		return NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActiveToken) &&
			ActiveToken == PrimarySessionToken &&
			LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) &&
			LatestToken == PrimarySessionToken &&
			ActiveEndpointBootstrapSecrets.Find(PlayerUniqueId, ActiveSecret) &&
			ActiveSecret == EndpointBootstrapSecret;
	}

	bool IsLatestPrimarySession(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken) const
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 LatestToken = 0;
		return PrimarySessionToken != 0 &&
			LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) &&
			LatestToken == PrimarySessionToken;
	}

	bool IsPrimarySessionActive(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken) const
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 ActiveToken = 0;
		uint64 LatestToken = 0;
		return PrimarySessionToken != 0 &&
			NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActiveToken) &&
			ActiveToken == PrimarySessionToken &&
			LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) &&
			LatestToken == PrimarySessionToken;
	}

	bool GetActivePrimarySessionToken(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		uint64& OutPrimarySessionToken) const
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		OutPrimarySessionToken = 0;
		uint64 ActiveToken = 0;
		uint64 LatestToken = 0;
		if (!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActiveToken) ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) ||
			ActiveToken == 0 || ActiveToken != LatestToken)
		{
			return false;
		}
		OutPrimarySessionToken = ActiveToken;
		return true;
	}

	template <typename EffectType>
	bool TryExecutePrimarySessionActive(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken,
		EffectType&& Effect)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 ActiveToken = 0;
		uint64 LatestToken = 0;
		if (PrimarySessionToken == 0 ||
			!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActiveToken) ||
			ActiveToken != PrimarySessionToken ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) ||
			LatestToken != PrimarySessionToken)
		{
			return false;
		}
		Forward<EffectType>(Effect)();
		return true;
	}

	// Targeted RPCs may be produced after the authenticated primary connection exists but before
	// its secondary endpoint is published. Such work is intentionally primary-session scoped only
	// during that pre-route window. Once this primary has published any endpoint generation, even a
	// generation that is now removing or has been superseded by a same-primary rebind, a delayed
	// zero-generation item is stale and must not enter the route-bound RPC archive.
	template <typename EffectType>
	bool TryExecutePrimarySessionAwaitingEndpoint(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken,
		EffectType&& Effect)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 ActiveToken = 0;
		uint64 LatestToken = 0;
		FTsRepEndpointLifecycleState EndpointState;
		if (PrimarySessionToken == 0 ||
			!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActiveToken) ||
			ActiveToken != PrimarySessionToken ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) ||
			LatestToken != PrimarySessionToken ||
			(LatestEndpointGenerations.Find(PlayerUniqueId, EndpointState) &&
				EndpointState.PrimarySessionToken == PrimarySessionToken))
		{
			return false;
		}
		Forward<EffectType>(Effect)();
		return true;
	}

	// Atomically validates a queued targeted RPC and resolves the archive generation it owns. A
	// generation-zero item is accepted while its primary is awaiting an endpoint and may also cross
	// publication of that primary's first route. It is rejected after removal or any same-primary
	// rebind. Effect receives (ResolvedEndpointGeneration, bAllowPreRoutePromotion).
	template <typename EffectType>
	bool TryExecuteTargetedRPCSession(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 CapturedEndpointGeneration,
		const uint64 PrimarySessionToken,
		EffectType&& Effect)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 ActiveToken = 0;
		uint64 LatestToken = 0;
		if (PrimarySessionToken == 0 ||
			!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActiveToken) ||
			ActiveToken != PrimarySessionToken ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) ||
			LatestToken != PrimarySessionToken)
		{
			return false;
		}

		FTsRepEndpointLifecycleState State;
		const bool bHasState = LatestEndpointGenerations.Find(PlayerUniqueId, State);
		if (CapturedEndpointGeneration != 0)
		{
			if (!bHasState || !State.bRouteActive ||
				State.Generation != CapturedEndpointGeneration ||
				State.PrimarySessionToken != PrimarySessionToken)
			{
				return false;
			}
			Forward<EffectType>(Effect)(
				State.Generation, State.PrimaryRouteOrdinal == 1);
			return true;
		}

		if (bHasState && State.PrimarySessionToken == PrimarySessionToken)
		{
			if (!State.bRouteActive || State.PrimaryRouteOrdinal != 1)
			{
				return false;
			}
			Forward<EffectType>(Effect)(State.Generation, true);
			return true;
		}

		Forward<EffectType>(Effect)(0, true);
		return true;
	}

	bool GetEndpointLifecycleState(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		FTsRepEndpointLifecycleState& OutState) const
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		return LatestEndpointGenerations.Find(PlayerUniqueId, OutState);
	}

	bool BeginPrimarySessionCleanup(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 LatestToken = 0;
		if (!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestToken) ||
			LatestToken != PrimarySessionToken)
		{
			return false;
		}
		uint64 ActiveToken = 0;
		if (NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActiveToken) &&
			ActiveToken == PrimarySessionToken)
		{
			{
				FWriteScopeLock EndpointLock(PrimaryEndpointLock);
				if (const FPrimaryEndpointSnapshot* Active = ActivePrimaryEndpoints.Find(PlayerUniqueId);
					Active && Active->PrimarySessionToken == PrimarySessionToken)
				{
					RememberRetiredPrimaryEndpointLocked(PlayerUniqueId, Active->Endpoint);
					ActivePrimaryEndpoints.Remove(PlayerUniqueId);
				}
			}
			NetConnectionsLocalPlayerIds.Remove(PlayerUniqueId);
			ActiveEndpointBootstrapSecrets.Remove(PlayerUniqueId);
		}
		return true;
	}

	bool TryPublishEndpointRoute(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken,
		const uint64 EndpointGeneration,
		const uint64 WireSessionId,
		const FTsRepEndpointKey* EndpointForDiagnostics = nullptr,
		const uint64 ExpectedPreviousGeneration = 0,
		const uint64 ExpectedPreviousPrimarySessionToken = 0)
	{
		if (PlayerUniqueId == 0 || PrimarySessionToken == 0 || EndpointGeneration == 0 ||
			WireSessionId == 0)
		{
			return false;
		}
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 LatestPrimaryToken = 0;
		uint64 ActivePrimaryToken = 0;
		if (!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestPrimaryToken) ||
			LatestPrimaryToken != PrimarySessionToken ||
			!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActivePrimaryToken) ||
			ActivePrimaryToken != PrimarySessionToken)
		{
			TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::StaleRouteCommitReject, TEXT("primary_session_changed"));
			return false;
		}
		FTsRepEndpointLifecycleState ExistingState;
		const bool bHasExistingState =
			LatestEndpointGenerations.Find(PlayerUniqueId, ExistingState);
		if (ExpectedPreviousGeneration != 0 &&
			(!bHasExistingState ||
			 ExistingState.Generation != ExpectedPreviousGeneration ||
			 ExistingState.PrimarySessionToken != ExpectedPreviousPrimarySessionToken ||
			 !ExistingState.bRouteActive))
		{
			return false;
		}
		if (bHasExistingState && ExistingState.InFlightRPCDispatches != 0)
		{
			// The caller must retain the proof and retry after EndRPCDispatch.
			return false;
		}
		if (bHasExistingState && EndpointGeneration <= ExistingState.Generation)
		{
			TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::StaleGenerationReject, TEXT("route_commit"));
			TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::StaleRouteCommitReject, TEXT("route_generation_changed"));
			return false;
		}
		const uint64 PrimaryRouteOrdinal =
			bHasExistingState && ExistingState.PrimarySessionToken == PrimarySessionToken
				? ExistingState.PrimaryRouteOrdinal + 1
				: 1;
		LatestEndpointGenerations.Add(
			PlayerUniqueId,
			FTsRepEndpointLifecycleState{
				EndpointGeneration, PrimarySessionToken, WireSessionId, true,
				PrimaryRouteOrdinal, 0});
		if (EndpointForDiagnostics) TsRepIPv6Diagnostics::RecordSecondaryRoute(*EndpointForDiagnostics);
		return true;
	}

#if WITH_DEV_AUTOMATION_TESTS
	// Compatibility shim for lifecycle tests written before the wire-session field existed. Production
	// code has no three-argument overload and must publish the authenticated admission nonce explicitly.
	bool TryPublishEndpointRoute(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 PrimarySessionToken,
		const uint64 EndpointGeneration)
	{
		return TryPublishEndpointRoute(
			PlayerUniqueId,
			PrimarySessionToken,
			EndpointGeneration,
			EndpointGeneration);
	}
#endif

	bool IsFirstEndpointRouteForPrimary(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken) const
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		return EndpointGeneration != 0 && PrimarySessionToken != 0 &&
			LatestEndpointGenerations.Find(PlayerUniqueId, State) &&
			State.Generation == EndpointGeneration &&
			State.PrimarySessionToken == PrimarySessionToken &&
			State.PrimaryRouteOrdinal == 1;
	}

	bool IsEndpointRouteActive(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken) const
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		uint64 LatestPrimaryToken = 0;
		uint64 ActivePrimaryToken = 0;
		return EndpointGeneration != 0 && PrimarySessionToken != 0 &&
			LatestEndpointGenerations.Find(PlayerUniqueId, State) &&
			State.Generation == EndpointGeneration &&
			State.PrimarySessionToken == PrimarySessionToken && State.bRouteActive &&
			LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestPrimaryToken) &&
			LatestPrimaryToken == PrimarySessionToken &&
			NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActivePrimaryToken) &&
			ActivePrimaryToken == PrimarySessionToken;
	}

	bool TryGetActiveEndpointWireSessionId(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken,
		uint64& OutWireSessionId) const
	{
		OutWireSessionId = 0;
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		uint64 LatestPrimaryToken = 0;
		uint64 ActivePrimaryToken = 0;
		if (PlayerUniqueId == 0 || EndpointGeneration == 0 || PrimarySessionToken == 0 ||
			!LatestEndpointGenerations.Find(PlayerUniqueId, State) ||
			State.Generation != EndpointGeneration ||
			State.PrimarySessionToken != PrimarySessionToken || !State.bRouteActive ||
			State.WireSessionId == 0 ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestPrimaryToken) ||
			LatestPrimaryToken != PrimarySessionToken ||
			!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActivePrimaryToken) ||
			ActivePrimaryToken != PrimarySessionToken)
		{
			TsRepIPv6Diagnostics::Record(TsRepIPv6Diagnostics::EEvent::EndpointLookupMiss, TEXT("active_wire_session_lookup"));
			return false;
		}
		OutWireSessionId = State.WireSessionId;
		return true;
	}

	bool IsExactEndpointRouteRemoving(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken) const
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		// Exact local registry/socket teardown survives a successor primary registration. A newly
		// published endpoint replaces this tuple and revokes even these local-only effects.
		return EndpointGeneration != 0 && PrimarySessionToken != 0 &&
			LatestEndpointGenerations.Find(PlayerUniqueId, State) &&
			State.Generation == EndpointGeneration &&
			State.PrimarySessionToken == PrimarySessionToken && !State.bRouteActive;
	}

	bool IsEndpointRouteCleanupAuthorized(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 EndpointPrimarySessionToken,
		const uint64 CleanupPrimarySessionToken) const
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 LatestPrimaryToken = 0;
		uint64 ActivePrimaryToken = 0;
		// Zero/zero is a separate primary-scoped cleanup lease for a connection that disconnected
		// without publishing an endpoint. It deliberately does not reuse or retarget the predecessor
		// route tombstone, because doing so would grant already-queued predecessor commands authority
		// over the replacement primary's state.
		if (EndpointGeneration == 0 && EndpointPrimarySessionToken == 0)
		{
			return CleanupPrimarySessionToken != 0 &&
				LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestPrimaryToken) &&
				LatestPrimaryToken == CleanupPrimarySessionToken &&
				!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActivePrimaryToken);
		}

		FTsRepEndpointLifecycleState State;
		if (EndpointGeneration == 0 || EndpointPrimarySessionToken == 0 ||
			CleanupPrimarySessionToken == 0 ||
			!LatestEndpointGenerations.Find(PlayerUniqueId, State) ||
			State.Generation != EndpointGeneration ||
			State.PrimarySessionToken != EndpointPrimarySessionToken || State.bRouteActive ||
			State.CleanupPrimarySessionToken != CleanupPrimarySessionToken ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestPrimaryToken) ||
			LatestPrimaryToken != CleanupPrimarySessionToken)
		{
			return false;
		}
		// Normal endpoint teardown may run while its primary UNetConnection is still active.
		// Replacement-authorized cleanup is valid only after that replacement primary was retired.
		return CleanupPrimarySessionToken == EndpointPrimarySessionToken ||
			!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActivePrimaryToken);
	}

	bool BeginEndpointRouteRemoval(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		// The current exact endpoint remains removable after a replacement primary registers but before
		// that replacement publishes a route. Publication, rather than primary registration, supersedes
		// this endpoint lifecycle tuple.
		if (!LatestEndpointGenerations.Find(PlayerUniqueId, State) ||
			State.Generation != EndpointGeneration ||
			State.PrimarySessionToken != PrimarySessionToken || !State.bRouteActive)
		{
			return false;
		}
		State.bRouteActive = false;
		State.CleanupPrimarySessionToken = PrimarySessionToken;
		LatestEndpointGenerations.Add(PlayerUniqueId, State);
		return true;
	}

	// UGameNetConnection cleanup invalidates the primary before the rep-thread cleanup command is
	// consumed. A replacement primary can therefore be latest while the per-thread client registry
	// still owns the predecessor endpoint. Authorize that exact endpoint atomically with the cleaned
	// primary token: a third primary registering before this transition makes the command stale.
	bool BeginEndpointRouteRemovalForPrimaryCleanup(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 EndpointPrimarySessionToken,
		const uint64 CleanedPrimarySessionToken)
	{
		if (PlayerUniqueId == 0 || EndpointGeneration == 0 ||
			EndpointPrimarySessionToken == 0 || CleanedPrimarySessionToken == 0)
		{
			return false;
		}
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		uint64 LatestPrimaryToken = 0;
		if (!LatestEndpointGenerations.Find(PlayerUniqueId, State) ||
			State.Generation != EndpointGeneration ||
			State.PrimarySessionToken != EndpointPrimarySessionToken || !State.bRouteActive ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestPrimaryToken) ||
			LatestPrimaryToken != CleanedPrimarySessionToken ||
			NetConnectionsLocalPlayerIds.Contains(PlayerUniqueId))
		{
			return false;
		}
		State.bRouteActive = false;
		State.CleanupPrimarySessionToken = CleanedPrimarySessionToken;
		LatestEndpointGenerations.Add(PlayerUniqueId, State);
		return true;
	}

	template <typename EffectType>
	bool TryExecuteEndpointRouteActive(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken,
		EffectType&& Effect)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		uint64 LatestPrimaryToken = 0;
		uint64 ActivePrimaryToken = 0;
		if (EndpointGeneration == 0 || PrimarySessionToken == 0 ||
			!LatestEndpointGenerations.Find(PlayerUniqueId, State) ||
			State.Generation != EndpointGeneration ||
			State.PrimarySessionToken != PrimarySessionToken || !State.bRouteActive ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestPrimaryToken) ||
			LatestPrimaryToken != PrimarySessionToken ||
			!NetConnectionsLocalPlayerIds.Find(PlayerUniqueId, ActivePrimaryToken) ||
			ActivePrimaryToken != PrimarySessionToken)
		{
			return false;
		}
		Forward<EffectType>(Effect)();
		return true;
	}

	template <typename EffectType>
	bool TryExecuteExactEndpointRouteRemoving(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 PrimarySessionToken,
		EffectType&& Effect)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		FTsRepEndpointLifecycleState State;
		// Exact-local work is intentionally independent of the current primary. It may only mutate the
		// BroadcastClients entry identified by this exact endpoint tuple.
		if (EndpointGeneration == 0 || PrimarySessionToken == 0 ||
			!LatestEndpointGenerations.Find(PlayerUniqueId, State) ||
			State.Generation != EndpointGeneration ||
			State.PrimarySessionToken != PrimarySessionToken || State.bRouteActive)
		{
			return false;
		}
		Forward<EffectType>(Effect)();
		return true;
	}

	template <typename EffectType>
	bool TryExecuteEndpointRouteCleanup(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId,
		const uint64 EndpointGeneration,
		const uint64 EndpointPrimarySessionToken,
		const uint64 CleanupPrimarySessionToken,
		EffectType&& Effect)
	{
		FScopeLock Lock(&ConnectionLifecycleMutex);
		uint64 LatestPrimaryToken = 0;
		// A zero/zero endpoint tuple with a non-zero cleanup token owns only the latest inactive
		// primary session. A newer registration atomically revokes it. Endpoint commands remain
		// bound to their immutable route tombstone and command-stamped cleanup token below.
		if (EndpointGeneration == 0 && EndpointPrimarySessionToken == 0)
		{
			if (CleanupPrimarySessionToken == 0 ||
				!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestPrimaryToken) ||
				LatestPrimaryToken != CleanupPrimarySessionToken ||
				NetConnectionsLocalPlayerIds.Contains(PlayerUniqueId))
			{
				return false;
			}
			Forward<EffectType>(Effect)(CleanupPrimarySessionToken);
			return true;
		}

		FTsRepEndpointLifecycleState State;
		// Player-wide state is not route-owned. Bind its cleanup to the primary that authorized the
		// tombstone, so registering a successor revokes delayed archive/relevancy/NetGUID/actor work.
		if (EndpointGeneration == 0 || EndpointPrimarySessionToken == 0 ||
			CleanupPrimarySessionToken == 0 ||
			!LatestEndpointGenerations.Find(PlayerUniqueId, State) ||
			State.Generation != EndpointGeneration ||
			State.PrimarySessionToken != EndpointPrimarySessionToken || State.bRouteActive ||
			State.CleanupPrimarySessionToken != CleanupPrimarySessionToken ||
			!LatestNetConnectionSessionTokens.Find(PlayerUniqueId, LatestPrimaryToken) ||
			LatestPrimaryToken != CleanupPrimarySessionToken ||
			(CleanupPrimarySessionToken != EndpointPrimarySessionToken &&
				NetConnectionsLocalPlayerIds.Contains(PlayerUniqueId)))
		{
			return false;
		}
		Forward<EffectType>(Effect)(CleanupPrimarySessionToken);
		return true;
	}

    // Server Side: Write/Read, Client Side: Read Only.
    // Server Side only.
    // Cache the current world to access conveniently.
    IGameNetDriverInterface* NetDriver = nullptr;
    uint16 DSPort = 0;
    // Use to identify DS from Router.
    uint16 ServerDSPort = 0;

    TAtomic<uint16> NumClientsAccumulated = 0;

	TAtomic<uint32> ClientReceivedRawPacketTimeSeconds = 0;

	// TSAN ownership: live receive/proof reset is serialized by ClientEndpointHandshakeMutex
	// on Main; Stop clears after joining workers. The external GameCore game-thread
	// reset/getter also access these atomics; no plain reads/writes may alias them.
	TAtomic<uint16> CachedLastPacketID{0};

	TAtomic<uint16> CachedLastDividedPacketID{0};

    /** Server watermark byte to uniquely identify this dedicated server instance (server-side only) */
    TAtomic<uint8> ServerWatermark = 0;

    void DisorderCachedLastDividedPacketID(uint16 InValue)
    {
        if (CachedLastDividedPacketID.Load() < InValue)
        {
            return;
        }
        // Compare InValue directly, NOT (InValue - 2) > 0: InValue is uint16, so (0 - 2) wraps
        // to 65534 and would pass a "> 0" check, corrupting the high-water mark to ~65534.
        // Only back off by 2 when InValue is large enough to keep the result positive.
        if (InValue > 2)
        {
            CachedLastDividedPacketID = InValue - 2;
        }
        else
        {
            CachedLastDividedPacketID = 0;
        }
    }

    TAtomic<uint64> GFrameCounter = 0;

    TAtomic<uint64> GBytesSent = 0;

    TAtomic<bool> bIsNetProfileEnabled = false;

    // Mirrors tsrep.WsDebug.SendBandwidthRecords (EnableNetProfile StreamMask bit2).
    // When false, the Bandwidth Viewer stream is filtered out at the WS broadcast step, so there is
    // no point collecting the data: the server-side D_BandwidthData push sites skip the push
    // entirely (no serialize/queue/ring-buffer/drain work) instead of producing records that get
    // discarded at the end. Kept in sync with the CVar via its OnChanged callback, so direct
    // console toggling is honored too. Default true matches the CVar default of 1.
    TAtomic<bool> bBandwidthRecordsStreamEnabled = true;

    TMap<UClass*, TArray<FBPRepPropertiesData>> BPRepProperties;

    // MAX_uint32 stand for any NetGUID,
    // use to remove all.
    FNetworkGUID AnyNetGUID = FNetworkGUID::CreateFromIndex(MAX_uint32 >> 1, false);

    // Client-side reliable client->server RPC ack/resend state machine.
    // Self-contained: allocate id -> track sent packet -> acknowledge -> resend on
    // timeout -> give up. See FTsRepReliableRpcTracker for the full contract.
    FTsRepReliableRpcTracker ReliableRPCs;

    // Shared Stat info to GameThread.
    FTsRepNetProfileInfo NetProfileInfo_GameThread;
    FTsRepClientProfileInfo ClientProfileInfo_GameThread;

    // Local client ping cache in milliseconds.
    // Written from game-thread callbacks (e.g. PlayerState ping updates),
    // read from worker threads for reconnect pacing.
    TAtomic<uint16> LocalClientPingMs = 0;

    // Client map travel can synchronously block the game thread for much longer than the normal
    // reconnect budget. The module map delegates maintain this flag; the rep worker keeps probing
    // during the load but does not count those probes as connection failures.
    TAtomic<bool> bClientMapLoadInProgress = false;

    // Wall-clock stamp of the last client game-thread tick. The rep worker keeps its handshake
    // budgets on a wall clock, but a stalled game thread makes the peer's liveness unobservable
    // while those budgets keep burning. BlockTillLevelStreamingCompleted sits *outside* the
    // PreLoadMap/PostLoadMapWithWorld window that bClientMapLoadInProgress covers, so a 44 s
    // room-transition stall used to exhaust the endpoint-proof retry budget and close a healthy
    // connection. The rep worker now pauses (and restarts) that budget while this stamp is stale.
    // 0.0 means "never stamped" and is treated as not stalled.
    TAtomic<double> ClientGameThreadHeartbeatSeconds = 0.0;

    // A reconnect failure is posted from the rep worker to the game thread. Map transitions and
    // packet recovery bump this generation so a callback that became stale while queued is ignored.
    // These values intentionally survive generic cache clearing and world cleanup.
    TAtomic<uint32> ClientReconnectStateGeneration = 0;
    TAtomic<uint32> ClientReconnectFailureDeliveredGeneration = 0;

    FORCEINLINE float GetTimeoutSecondsByLocalPing(const float InFallbackSeconds) const
    {
        const uint16 PingMs = LocalClientPingMs.Load();
        if (PingMs == 0)
        {
            return InFallbackSeconds;
        }

        // <100ms -> +1s, 100~200ms -> +2s, and so on, but never below the configured fallback.
        const int32 BucketSeconds = FMath::Max(1, FMath::DivideAndRoundUp(static_cast<int32>(PingMs), 100));
        return InFallbackSeconds + static_cast<float>(BucketSeconds);
    }

    // Bandwidth profile records drained from the Profile thread, consumed by the game thread (WS server).
    // Guarded by BandwidthRecordsMutex.
    FCriticalSection BandwidthRecordsMutex;
    TArray<FBandwidthProfileSingleData> BandwidthRecords_GameThread;

    // Client-side (receiver) bandwidth records drained from the client Main rep thread, consumed by the
    // game thread (client WS server). Guarded by ClientBandwidthRecordsMutex. Bounded to a recent window
    // on drain so a paused/absent dashboard can't grow this unboundedly.
    FCriticalSection ClientBandwidthRecordsMutex;
    TArray<FClientBandwidthRecord> ClientBandwidthRecords_GameThread;


	// Active primary session token for each endpoint-derived player id. The latest-token map is a
	// tombstone retained after cleanup, allowing delayed teardown commands to identify themselves as
	// stale after a same-id reconnect has replaced the connection.
    TThreadSafeMapRW<PLAYER_UNIQUE_TYPE, uint64> NetConnectionsLocalPlayerIds;
    TThreadSafeMapRW<PLAYER_UNIQUE_TYPE, uint64> LatestNetConnectionSessionTokens;
	TThreadSafeMapRW<PLAYER_UNIQUE_TYPE, FGuid> ActiveEndpointBootstrapSecrets;
	// High-water mark for secondary endpoint routes. It intentionally survives route removal until
	// cache reset so delayed Add/Accept/Undo/Remove fan-outs cannot affect a newer generation.
	TThreadSafeMapRW<PLAYER_UNIQUE_TYPE, FTsRepEndpointLifecycleState> LatestEndpointGenerations;
	mutable FCriticalSection ConnectionLifecycleMutex;

private:
	struct FPrimaryEndpointSnapshot
	{
		uint64 PrimarySessionToken = 0;
		FTsRepEndpointKey Endpoint;
	};
	struct FRecentPrimaryEndpointSnapshot
	{
		PLAYER_UNIQUE_TYPE PlayerUniqueId = 0;
		uint64 Sequence = 0;
		FTsRepEndpointKey Endpoint;
	};
	static constexpr int32 MaxRecentPrimaryEndpoints = 4096;
	// Lock order for writers: ConnectionLifecycleMutex, then PrimaryEndpointLock.
	// Readers of this diagnostic snapshot take only PrimaryEndpointLock because route
	// callbacks may already hold ConnectionLifecycleMutex when they format a log.
	mutable FRWLock PrimaryEndpointLock;
	TMap<PLAYER_UNIQUE_TYPE, FPrimaryEndpointSnapshot> ActivePrimaryEndpoints;
	TMap<PLAYER_UNIQUE_TYPE, FRecentPrimaryEndpointSnapshot> RecentPrimaryEndpoints;
	TArray<FRecentPrimaryEndpointSnapshot> RecentPrimaryEndpointRing;
	int32 RecentPrimaryEndpointRingNext = 0;
	uint64 RecentPrimaryEndpointSequence = 0;

	// Called with PrimaryEndpointLock held for writing.
	void RememberRetiredPrimaryEndpointLocked(
		const PLAYER_UNIQUE_TYPE PlayerUniqueId, const FTsRepEndpointKey& Endpoint)
	{
		const FRecentPrimaryEndpointSnapshot Snapshot{
			PlayerUniqueId, ++RecentPrimaryEndpointSequence, Endpoint };
		if (RecentPrimaryEndpointRing.Num() < MaxRecentPrimaryEndpoints)
		{
			RecentPrimaryEndpointRing.Add(Snapshot);
		}
		else
		{
			const FRecentPrimaryEndpointSnapshot& Evicted =
				RecentPrimaryEndpointRing[RecentPrimaryEndpointRingNext];
			if (const FRecentPrimaryEndpointSnapshot* Current = RecentPrimaryEndpoints.Find(Evicted.PlayerUniqueId);
				Current && Current->Sequence == Evicted.Sequence)
			{
				RecentPrimaryEndpoints.Remove(Evicted.PlayerUniqueId);
			}
			RecentPrimaryEndpointRing[RecentPrimaryEndpointRingNext] = Snapshot;
			RecentPrimaryEndpointRingNext = (RecentPrimaryEndpointRingNext + 1) % MaxRecentPrimaryEndpoints;
		}
		RecentPrimaryEndpoints.Add(PlayerUniqueId, Snapshot);
	}

public:

	TThreadSafeMapRW<PLAYER_UNIQUE_TYPE, FVector_NetQuantize> PlayerLocationList;

private:
	// Always acquire this lock before ObjLocationList's internal lock. Only live registrations
	// are retained; the serial survives resets so old queue entries cannot match a reused id.
	mutable FRWLock ObjectLocationLifetimeLock;
	TMap<OBJECT_UNIQUE_TYPE, uint64> ObjectLocationGenerations;
	uint64 ObjectLocationRegistrationSerial = 0;
public:
    TThreadSafeMapRW<OBJECT_UNIQUE_TYPE, FVector_NetQuantize> ObjLocationList;

    TThreadSafeMapRW<OBJECT_UNIQUE_TYPE, uint64> ObjNetGUIDList;

    TThreadSafeMapRW<OBJECT_UNIQUE_TYPE, TMap<FString, FServerAddNetTypeData>> ObjsPendingAddNetType;

    TThreadSafeSetRW<FObjUniqueIdVectorPair> sCachedBatchObjGridLocations;

    // Batch caches for player/object relevancy updates, drained by the Variables thread in
    // ServerTickSavePlayerObjRelevancy. Process-wide (NOT thread_local) on purpose: the producers
    // run on several threads -- the game thread (FTsRepInstance::SavePlayerActorRelevancy,
    // FTsRepBpUtils::DoHandlePlayerLogin) and the rep thread that handles Msg_NetGUIDNotAck --
    // while only the Variables thread ever flushes. With per-thread storage every non-Variables
    // producer's entries were stranded in its own TLS slot: relevancy was never sent, NetGUID
    // NotAck recovery never ran, and the sets grew without bound.
    // Forced entries are kept in a separate set so a forced flush does not drag unrelated ordinary
    // updates along, and so ordinary entries cannot downgrade a forced one for the same key.
    // Few producers and a batch that flushes at <=GPlayerObjRelevancyBatchSizeMax entries every
    // GObjBatchMaxFlushInterval, so lock contention is low -- 4 segments instead of the default 16
    // keeps the up-front per-segment reserve from costing ~1.5MB for two near-empty sets.
    TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute> sCachedBatchPlayerObjRelevancies{ 4 };
    TThreadSafeSetRW<FTsRepPlayerObjRelevancyRoute> sCachedBatchForcedPlayerObjRelevancies{ 4 };

    // Track (ObjId -> PlayerId -> count) for objects that are relevant but distance exceeds threshold.
    // Written exclusively by the rep thread. When a pair's count reaches the resend threshold the
    // pair is moved to IrregularDistancePendingResendQueue and the count entry is cleared.
    TThreadSafeMapRW<OBJECT_UNIQUE_TYPE, TMap<PLAYER_UNIQUE_TYPE, int32>> IrregularDistanceCountMap;

    // MPSC queue: rep thread enqueues (ObjId, PlayerId) pairs that have exceeded the irregularity
    // threshold; game thread drains once per ServerReplicateActors tick via ProcessActor.
    TQueue<TPair<OBJECT_UNIQUE_TYPE, PLAYER_UNIQUE_TYPE>, EQueueMode::Mpsc> IrregularDistancePendingResendQueue;

    void AddRepProperty(UClass* InClass, const FString& InKey, ELifetimeCondition InCond, bool bInNeedCompare);

	FTsRepArchive* GetTsRepArchive(UClass* InClass);

    TMap<uint64, uint8> GetPlayerPings() const;
    TMap<uint64, FIntVector> GetPlayerLocationsForDebug() const;

    // Client Ack Mechanism.
	bool IsObjAcked(const FNetworkGUID& InNetGUID);
	bool MarkObjAcked(const FNetworkGUID& InNetGUID, bool bAcked = true);
    TArray<UObject*> GetAckedObjs() const;

    // --- Client world-epoch (seamless-travel guard) ---------------------------------------------
    // On a seamless travel the client's GuidCache is wiped and rebuilt with fresh NetGUIDs, but the
    // (continuous) UDP rep stream can still deliver obj-specific property packets that were queued
    // for the PREVIOUS world's NetGUIDs. Those GUIDs will never resolve in the new world, so the
    // obj-data condition task would otherwise spin the full retry window for each one. We bump a
    // monotonic epoch on every client world reset and stamp the time; the obj-data retry path uses
    // IsWithinClientWorldResetGrace() to fail-fast (give up immediately, no 300-frame spin) for
    // packets that can't resolve right after a travel. Atomics: written on the game thread (world
    // cleanup delegate), read on the game thread (condition task) - atomic purely for safety.
    TAtomic<uint32> ClientWorldEpoch = 0;
    TAtomic<double> ClientWorldEpochResetTimeSeconds = 0.0;

    // Bump the epoch and stamp the reset time. Call when the client tears down a world on travel.
    void OnClientWorldReset();

    // True if we are still within the post-travel grace window (default 5s, cvar-tunable). During
    // this window an un-resolvable obj-data packet is treated as an expected stale-travel straggler.
    bool IsWithinClientWorldResetGrace() const;

    // Class registry stored in a thread-safe array wrapper.
    // A sorted snapshot is built when querying class index.
    TThreadSafeArrayRW<UClass*> CachedClasses = TThreadSafeArrayRW<UClass*>(1);

    // Maps object unique ID -> UClass* so we can resolve a class from an object ID.
    TThreadSafeMapRW<uint32, UClass*> ObjIdToClassMap;

    // Inserts InClass into CachedClasses if absent.
    void AddCachedClass(UClass* InClass)
    {
        if (!InClass)
        {
            return;
        }

        CachedClasses.AddUnique(InClass);
    }

    // Returns the sorted index (by class name) of the class that owns ObjUniqueId,
    // or INDEX_NONE if not found.
    int32 GetClassIndex(uint32 ObjUniqueId) const
    {
        UClass* FoundClass = nullptr;
        if (!ObjIdToClassMap.Find(ObjUniqueId, FoundClass) || !FoundClass)
        {
            return INDEX_NONE;
        }

        TArray<UClass*> CachedClassesSnapshot = CachedClasses.ToArray();
        CachedClassesSnapshot.Sort([](const UClass& A, const UClass& B)
        {
            return A.GetName() < B.GetName();
        });

        return CachedClassesSnapshot.IndexOfByKey(FoundClass);
    }

private:
    TThreadSafeMapRW<uint64, double> ClientAckedNetGUIDs;
	TMap<UClass*, FTsRepArchive> ClientCachedTsRepArchives;
};

class REPMULTITHREADS_API FTsRepThread
{
public:

    // 仅游戏线程调用：创建缺失的工作线程，切图时复用有效线程；单线程模式共用 Main。
    FTsRepRunnable* Init(ETsRepFunType InType);
    FTsRepRunnable* Get(ETsRepFunType InType = ERepFun_Main);

    // Operator overload for convenient access: FTsRep::Thread()[Type]
    FTsRepRunnable* operator[](ETsRepFunType InType) { return Get(InType); }

    TArray<ETsRepFunType> GetActiveThreadTypes();
    TArray<ETsRepFunType> GetActiveObjPlayerThreadTypes();
    TArray<ETsRepFunType> GetActiveObjPlayerRPCThreadTypes();
    TArray<ETsRepFunType> GetActiveReplicationVariablesThreadTypes();
    void ClientInit(UNetConnection* InConn, uint16 InSocketPort, const FURL& InCachedURL);

    int32 Num();

    bool IsValid();

    // Idempotent for empty and partially initialized collections. Signals every existing runnable,
    // joins every existing thread, then destroys the runnable set.
    void Stop();

};

class REPMULTITHREADS_API FAsyncTaskManager
{
public:
    void Tick();
    FConditionTask* AddDelayTask(TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
        , const FString& InDebug
#endif
        , int32 InDelayFrames = 1);
    FConditionTask* AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask, TFunction<void()> InFailedTask
#if !UE_BUILD_SHIPPING
        , const FString& InDebug
#endif
        , int32 InMaxTryCount = MAX_int32);
    FConditionTask* AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
        , const FString& InDebug
#endif
        , int32 InMaxTryCount = MAX_int32);
    /**
     * Deadline-based variant of AddConditionTask. The task still polls its condition every Tick
     * (responsive, same as the int32 overload) but gives up after InMaxTrySeconds of wall-clock time
     * instead of after N ticks, so the give-up is FPS-independent (60 ticks = 1s only at 60 FPS).
     * Runs InFailedTask (if provided) when the deadline elapses. Use this for latency-sensitive waits
     * with a cheap condition where you want a stable time budget, e.g. a NetGUID-ack wait. Per-tick
     * cost: one FPlatformTime::Seconds() call + one compare, only on tasks created through this
     * overload. Pass a float literal (e.g. 10.f); a bare double literal is ambiguous against the
     * int32 overloads and fails to compile, which is the safe outcome.
     */
    FConditionTask* AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask, TFunction<void()> InFailedTask
#if !UE_BUILD_SHIPPING
        , const FString& InDebug
#endif
        , float InMaxTrySeconds);
    FConditionTask* AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
        , const FString& InDebug
#endif
        , float InMaxTrySeconds);
    /**
     * Rate-limited variant of AddConditionTask. (InMaxTrySeconds, InMaxTryCount) together define a
     * wall-clock retry rate: InMaxTryCount tries are spread evenly across InMaxTrySeconds, i.e. one
     * try every InMaxTrySeconds/InMaxTryCount seconds. The task gives up once InMaxTryCount tries are
     * spent (which lands inside the InMaxTrySeconds window when evenly spaced) and runs InFailedTask
     * (if provided). Use this for slow / expensive-to-poll / non-latency-sensitive conditions where
     * you want to avoid hammering the condition every tick. InMaxTryCount is REQUIRED (no default):
     * a seconds-only call selects the deadline overload above, not this one. Example:
     * AddConditionTask(..., 10.f, 10) = 10 tries over 10 seconds = ~1 try/sec. Per-tick cost: one
     * FPlatformTime::Seconds() call + one compare, only on tasks created through this overload.
     */
    FConditionTask* AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask, TFunction<void()> InFailedTask
#if !UE_BUILD_SHIPPING
        , const FString& InDebug
#endif
        , float InMaxTrySeconds, int32 InMaxTryCount);
    FConditionTask* AddConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
        , const FString& InDebug
#endif
        , float InMaxTrySeconds, int32 InMaxTryCount);
    FConditionTask* AddUnendedConditionTask(TFunction<bool()> InConditionTask, TFunction<void()> InTask
#if !UE_BUILD_SHIPPING
        , const FString& InDebug
#endif
    );
    void Clear();

    /** Check if a task with the given ID is still running */
    bool IsTaskRunning(uint64 InTaskID) const;

    /**
     * Thread-safe submission point for all cross-thread and retry task enqueues.
     * Many producer threads (network threads) call this; the game thread drains it
     * once per Tick(). Replaces the previous pair of lock-free FIFOs - a tiny critical
     * section over a TArray append has predictable, self-contained memory behavior and
     * avoids contending with / inflating the engine-wide lock-free link pool under the
     * high call frequency of AddDelayTask.
     */
    void EnqueueTask(FConditionTask* Task);

    TArray<FConditionTask*> UnendedConditionalTaskOnGameThread;

private:

    /**
     * Cross-thread submission inbox (MPSC). Guarded by IncomingTasksCS. Producers append
     * under the lock; the game thread swaps the whole array out in O(1) at the top of Tick().
     */
    FCriticalSection IncomingTasksCS;
    TArray<FConditionTask*> IncomingTasks;

    /** Game-thread-only scratch buffer the inbox is swapped into each tick (reused to avoid reallocs). */
    TArray<FConditionTask*> IncomingDrainBuffer;

    /** Game-thread-only ready queue. Tasks staged from the inbox last tick are executed here this tick. */
    TArray<FConditionTask*> ReadyTasks;

    /**
     * Tasks the current drain did not get to: either frame-gated (ReadyFrame still in the future) or
     * deferred because the per-tick time budget ran out. Swapped back into ReadyTasks at the end of
     * Tick so ordering stays FIFO -- deferred work keeps its place ahead of anything submitted since.
     */
    TArray<FConditionTask*> DeferredTasks;

    /** Set of active task IDs for quick lookup (game thread only - no locking needed) */
    TSet<uint64> ActiveTaskIDs;

    /** Prevents reentrant Tick and defers destructive clearing until the active callback retires. */
    bool bIsTicking = false;
    bool bClearRequested = false;

    /** Deletes all manager-owned tasks. Game thread only and never called while Tick is active. */
    void ClearInternal();

    /** Lets FConditionTask stop callback processing after a reentrant clear request. */
    bool IsClearRequested() const { return bClearRequested; }
    friend class FConditionTask;

    /** Internal helper to add task ID to tracking */
    void TrackTaskID(uint64 InTaskID);

    /** Internal helper to remove task ID from tracking */
    void UntrackTaskID(uint64 InTaskID);
};

UENUM()
enum ERPCCondition
{
    RPCCOND_None = 0,
    RPCCOND_SkipDS = 1,
    RPCCOND_SkipOwner = 2,
    RPCCOND_SkipDSOwner = 3,
    RPCCOND_MAX = 4,
};

class REPMULTITHREADS_API FTsRepRPC
{
public:
	template<class ObjectType, class... Params>
	static void Invoke(std::type_identity_t<ObjectType>* Object, void (ObjectType::*Method)(Params...),
		FName FunctionName, ERPCCondition Condition, std::type_identity_t<Params>... Values)
	{
		check(IsInGameThread());
		if (!IsValid(Object)) return;
		UFunction* Function = Object->FindFunction(FunctionName);
		if (!ensure(Function && Function->HasAnyFunctionFlags(FUNC_Net))) return;
		if (IsRunningDedicatedServer() ? Function->HasAnyFunctionFlags(FUNC_NetServer)
			: Function->HasAnyFunctionFlags(FUNC_NetClient | FUNC_NetMulticast))
		{
			(Object->*Method)(Values...);
			return;
		}

		// The sentinel also makes the parameterless case a valid C++ array.
		const void* Sources[] = { static_cast<const void*>(&Values)..., nullptr };
		QueueNative(Object, Function, Condition, Sources, sizeof...(Params));
	}

    static FNetworkGUID EnsureNetGUID(UObject* Obj);
    void Exec(UObject* Obj, const UFunction* InRPCFoundFunction, uint8* InParamMemoryBlock, ERPCCondition LifetimeCondition = RPCCOND_None);
    void RegisterNetGUID(UObject* TargetObj, UObject* OpObj);

#if WITH_DEV_AUTOMATION_TESTS
    // Exercises the production property writer in RPC archive round-trip tests.
    static void SerializeRPCPropertiesForTest(const UFunction* InRPCFoundFunction, uint8* InParamMemoryBlock,
                                              FTsRepWriter& TsRepWriter, UPackageMap* PackageMap,
                                              class UGameNetDriver* NetDriver, TArray<FTsRepNetGUIDPairData>& OutNetGUIDs);
#endif

private:
	static void QueueNative(UObject* Object, UFunction* Function, ERPCCondition Condition,
		const void* const* Sources, int32 Count);

    // Core RPC execution logic extracted from lambda for better performance
    static void DoTsRepExec(UObject* Obj, const UFunction* InRPCFoundFunction, uint8* InParamMemoryBlock, ERPCCondition LifetimeCondition);

    // Property serialization helper extracted from nested lambda
    static void SerializeRPCProperties(const UFunction* InRPCFoundFunction, uint8* InParamMemoryBlock,
                                       FTsRepWriter& TsRepWriter, UPackageMap* PackageMap,
                                       class UGameNetDriver* NetDriver, TArray<FTsRepNetGUIDPairData>& OutNetGUIDs);
};

class REPMULTITHREADS_API FTsRep
{
public:
	// Core Initialization and Status
	static bool IsValid();
	static void Stop();
	static FString ToString();

    static int32 AddNetType(UObject* NSObj, const FString& Key, const ETsNetSerializationParamType Type, const ETsRepReliableType ReliableType, const bool bUniversal, const ELifetimeCondition InLifetimeCondition, const ETsRepVisibleType InVisibleType);

    static void AddNetTypeGlobal(const FString& Key, const ETsNetSerializationParamType Type, ETsRepReliableType InReliableType);

    static void AddNetTypePrivate(const FString& Key, const ETsNetSerializationParamType Type, ETsRepReliableType InReliableType);

	static FTsRepInstance& Instance();

    static FTsRepRPC& RPC();

    static FTsRepCache& Cache();

    static FTsRepThread& Thread();

    static FAsyncTaskManager& Task();
};

template<class T>
void FTsRepInstance::PushGlobal(const FString& InKey, const T& InValue)
{
    check(IsInGameThread());
    IS_IN_SAME_THREAD();
    if constexpr (std::is_same_v<T, double>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushNumber(InKey, InValue);
    }
    else if constexpr (std::is_same_v<T, int64>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushBigInt(InKey, InValue);
    }
    else if constexpr (std::is_same_v<T, FString>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushStr(InKey, InValue);
    }
    else if constexpr (std::is_same_v<T, bool>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushBool(InKey, InValue);
    }
    else if constexpr (std::is_same_v<T, TArray<uint8>>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushStruct(InKey, InValue);
    }
    else if constexpr (std::is_same_v<T, FVector>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushVector(InKey, InValue);
    }
    else if constexpr (std::is_same_v<T, FRotator>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushRotator(InKey, InValue);
    }
    else if constexpr (std::is_same_v<T, FNetworkGUID>)
    {
        check(0); // FNetworkGUID should not be pushed as global variable.
    }
}

template<class T>
void FTsRepInstance::PushPrivate(uint64 InPlayerUniqueId, const FString& InKey, const T& InValue)
{
    check(IsInGameThread());
    IS_IN_SAME_THREAD();
    if constexpr (std::is_same_v<T, double>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushNumber(InKey, InValue, InPlayerUniqueId);
    }
    else if constexpr (std::is_same_v<T, int64>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushBigInt(InKey, InValue, InPlayerUniqueId);
    }
    else if constexpr (std::is_same_v<T, FString>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushStr(InKey, InValue, InPlayerUniqueId);
    }
    else if constexpr (std::is_same_v<T, bool>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushBool(InKey, InValue, InPlayerUniqueId);
    }
    else if constexpr (std::is_same_v<T, TArray<uint8>>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushStruct(InKey, InValue, InPlayerUniqueId);
    }
    else if constexpr (std::is_same_v<T, FVector>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushVector(InKey, InValue, InPlayerUniqueId);
    }
    else if constexpr (std::is_same_v<T, FRotator>)
    {
        FTsRep::Thread()[ERepFun_Variables]->PushRotator(InKey, InValue, InPlayerUniqueId);
    }
    else if constexpr (std::is_same_v<T, FNetworkGUID>)
    {
        check(0); // FNetworkGUID should not be pushed as private variable.
    }
}

template<class T>
void FTsRepInstance::Push(UObject* InObj, const FString& InKey, const T& InValue)
{
    check(IsInGameThread());
    IS_IN_SAME_THREAD();
    ITsRepExecObject* Interface = Cast<ITsRepExecObject>(InObj);
    uint32 ObjUniqueId = FTsRepUtils::GetUniqueID(InObj);
    checkf(Interface, TEXT("%s: %s"), *InObj->GetName(), *InKey);
    for (const auto NetType : FTsRep::Thread().GetActiveObjPlayerThreadTypes())
    {
        if constexpr (std::is_same_v<T, double>)
        {
            FTsRep::Thread()[NetType]->PushNumber(ObjUniqueId, InKey, InValue);
        }
        else if constexpr (std::is_same_v<T, int64>)
        {
            FTsRep::Thread()[NetType]->PushBigInt(ObjUniqueId, InKey, InValue, NS_BigInt);
        }
        else if constexpr (std::is_same_v<T, FString>)
        {
            FTsRep::Thread()[NetType]->PushStr(ObjUniqueId, InKey, InValue);
        }
        else if constexpr (std::is_same_v<T, bool>)
        {
            FTsRep::Thread()[NetType]->PushBool(ObjUniqueId, InKey, InValue);
        }
        else if constexpr (std::is_same_v<T, TArray<uint8>>)
        {
            FTsRep::Thread()[NetType]->PushStruct(ObjUniqueId, InKey, InValue);
        }
        else if constexpr (std::is_same_v<T, FVector>)
        {
            FTsRep::Thread()[NetType]->PushVector(ObjUniqueId, InKey, InValue);
        }
        else if constexpr (std::is_same_v<T, FRotator>)
        {
            FTsRep::Thread()[NetType]->PushRotator(ObjUniqueId, InKey, InValue);
        }
        else if constexpr (std::is_same_v<T, FNetworkGUID>)
        {
            FTsRep::Thread()[NetType]->PushObject(ObjUniqueId, InKey, InValue);
        }
    }
}
