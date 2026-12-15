// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"

struct REPMULTITHREADS_API FTsRepPortOwner
{
    uint32 Pid = 0;
    bool bIPv6 = false;
    FString Address;
    FString ImagePath;
    FString ImageName;
};

namespace TsRepPortOwner
{
    // 只在失败诊断或启动预检中查询，禁止在路由器每帧调用。
    REPMULTITHREADS_API TArray<FTsRepPortOwner> FindUdpOwners(uint16 Port);
    REPMULTITHREADS_API bool IsCurrentServerImage(const FString& ImageName);
    REPMULTITHREADS_API FString MakeFailureDetail(uint16 Port, int32 SocketError,
        const FTsRepPortOwner* Owner, bool bLegacyLordSuspected);
}
