// Copyright 2026 Mickie Zhou. All Rights Reserved.

#include "TsRepPortOwner.h"

#include "Misc/Paths.h"
#include "HAL/PlatformProcess.h"

#if PLATFORM_WINDOWS
#include "Windows/WindowsHWrapper.h"
#include "Windows/AllowWindowsPlatformTypes.h"
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include "Windows/HideWindowsPlatformTypes.h"
#endif

TArray<FTsRepPortOwner> TsRepPortOwner::FindUdpOwners(const uint16 Port)
{
    TArray<FTsRepPortOwner> Owners;
#if PLATFORM_WINDOWS
    for (const ULONG Family : { AF_INET, AF_INET6 })
    {
        ULONG Size = 0;
        if (GetExtendedUdpTable(nullptr, &Size, false, Family, UDP_TABLE_OWNER_PID, 0) != ERROR_INSUFFICIENT_BUFFER)
            continue;
        TArray<uint8> Buffer;
        DWORD Result = ERROR_INSUFFICIENT_BUFFER;
        // 两次调用之间端点表可能增长；最多重试三次，避免启动路径无限循环。
        for (int32 Attempt = 0; Attempt < 3 && Result == ERROR_INSUFFICIENT_BUFFER; ++Attempt)
        {
            Buffer.SetNumUninitialized(Size);
            Result = GetExtendedUdpTable(Buffer.GetData(), &Size, false, Family, UDP_TABLE_OWNER_PID, 0);
        }
        if (Result != NO_ERROR) continue;
        auto AddOwner = [&Owners](uint32 Pid, bool bIPv6, const FString& Address)
        {
            FTsRepPortOwner& Owner = Owners.AddDefaulted_GetRef();
            Owner.Pid = Pid;
            Owner.bIPv6 = bIPv6;
            Owner.Address = Address;
            HANDLE Process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, Pid);
            if (Process)
            {
                WCHAR Path[32768];
                DWORD Length = UE_ARRAY_COUNT(Path);
                if (QueryFullProcessImageNameW(Process, 0, Path, &Length))
                {
                    Owner.ImagePath = FString(Length, Path);
                    Owner.ImageName = FPaths::GetCleanFilename(Owner.ImagePath);
                }
                CloseHandle(Process);
            }
        };
        if (Family == AF_INET)
        {
            const auto* Table = reinterpret_cast<const MIB_UDPTABLE_OWNER_PID*>(Buffer.GetData());
            for (DWORD Index = 0; Index < Table->dwNumEntries; ++Index)
            {
                const auto& Row = Table->table[Index];
                if (ntohs(static_cast<u_short>(Row.dwLocalPort)) != Port) continue;
                IN_ADDR Address;
                Address.S_un.S_addr = Row.dwLocalAddr;
                WCHAR Text[INET_ADDRSTRLEN] = {};
                InetNtopW(AF_INET, &Address, Text, UE_ARRAY_COUNT(Text));
                AddOwner(Row.dwOwningPid, false, Text);
            }
        }
        else
        {
            const auto* Table = reinterpret_cast<const MIB_UDP6TABLE_OWNER_PID*>(Buffer.GetData());
            for (DWORD Index = 0; Index < Table->dwNumEntries; ++Index)
            {
                const auto& Row = Table->table[Index];
                if (ntohs(static_cast<u_short>(Row.dwLocalPort)) != Port) continue;
                IN6_ADDR Address;
                FMemory::Memcpy(&Address, Row.ucLocalAddr, sizeof(Address));
                WCHAR Text[INET6_ADDRSTRLEN] = {};
                InetNtopW(AF_INET6, &Address, Text, UE_ARRAY_COUNT(Text));
                AddOwner(Row.dwOwningPid, true, FString::Printf(TEXT("[%s]%%%u"), Text, Row.dwLocalScopeId));
            }
        }
    }
#endif
    // 非 Windows 平台暂不枚举 /proc；未知占用者仍由 socket_error 和就绪门禁诊断。
    return Owners;
}

bool TsRepPortOwner::IsCurrentServerImage(const FString& ImageName)
{
    // A matching executable is only a hint to retry sooner. Registration still
    // requires the protocol handshake and never relies on an image name.
    return !ImageName.IsEmpty() &&
        ImageName.Equals(FPlatformProcess::ExecutableName(false), ESearchCase::IgnoreCase);
}

FString TsRepPortOwner::MakeFailureDetail(const uint16 Port, const int32 SocketError,
    const FTsRepPortOwner* Owner, const bool bLegacyLordSuspected)
{
    // 探测协议上限为 128 个 UTF-8 字节；只使用 ASCII 并截短文件名，保留 PID、端口和错误码。
    FString Image;
    if (Owner)
    {
        for (const TCHAR Character : Owner->ImageName.Left(24))
            Image.AppendChar(Character >= 32 && Character < 127 && Character != TEXT('/') && Character != TEXT(':')
                ? Character : TEXT('_'));
    }
    if (Image.IsEmpty()) Image = TEXT("unknown");
    return FString::Printf(TEXT("TSREP_ROUTER_NOT_READY:port=%u:bind=%d:holder=%u/%s/%s%s"),
        Port, SocketError, Owner ? Owner->Pid : 0, *Image,
        Owner ? (Owner->bIPv6 ? TEXT("ipv6") : TEXT("ipv4")) : TEXT("unknown"),
        bLegacyLordSuspected ? TEXT(":legacy_lord_suspected=1") : TEXT(""));
}
