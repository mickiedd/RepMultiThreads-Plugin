// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Containers/StaticArray.h"
#include "IPAddress.h"

// Deliberately NOT including SocketSubsystem.h: this header is pulled in by
// TsRepHandshakeAdmission.h, which is a pure state machine meant to be usable and testable without
// sockets (see its own header comment). A pointer is all the declaration below needs, so the heavy
// socket header stays in TsRepEndpoint.cpp where it is actually used.
class ISocketSubsystem;

/** Immutable, family-neutral endpoint value used at RepMultiThreads ownership boundaries. */
struct REPMULTITHREADS_API FTsRepEndpointKey
{
	uint8 Family = 0; // 4 or 6
	TStaticArray<uint8, 16> Address{};
	uint32 ScopeId = 0;
	uint16 Port = 0;

	// TStaticArray's default constructor deliberately leaves its elements indeterminate
	// (TArrayStorageElementAligned has a user-provided empty constructor), so the member
	// initializer above does NOT zero these bytes. Equality and hashing compare all sixteen,
	// so an indeterminate tail would make two keys for the same IPv4 endpoint compare unequal
	// and hash differently, breaking route-map lookups, and would put garbage bytes into the
	// router control envelope. Clear them explicitly.
	FTsRepEndpointKey()
	{
		FMemory::Memzero(Address.GetData(), 16);
	}

	bool IsValid(bool bAllowLoopback = false) const;
	bool IsIPv4() const { return Family == 4; }
	bool IsIPv6() const { return Family == 6; }
	bool IsLoopback() const;
	bool IsLinkLocal() const;
	/** Address family name for CreateSocket/CreateInternetAddr; never the process default. */
	FName GetProtocolType() const;
	/**
	 * The same family/address/scope with the port cleared. Used where accounting is per host
	 * rather than per socket (for example the per-source admission limit), so a client cannot
	 * escape a limit by varying its source port.
	 */
	FTsRepEndpointKey GetAddressOnly() const
	{
		FTsRepEndpointKey Result = *this;
		Result.Port = 0;
		return Result;
	}
	FString ToString() const;
	/** The bare address without port or IPv6 brackets: "192.168.1.20" or "2001:db8::1". */
	FString ToAddressString() const;
	/**
	 * Builds a socket-compatible address in THIS endpoint's family. The returned object is
	 * owned by the caller: it is the mutable FInternetAddr the receiving thread derives from
	 * the immutable key (plan section 7). Never falls back to CreateInternetAddr()'s default
	 * family, which is IPv4 on every platform.
	 *
	 * Windows/Linux native scope is preserved without a string round trip.
	 */
	TSharedPtr<FInternetAddr> ToInternetAddr(ISocketSubsystem* Subsystem) const;
	static bool FromInternetAddr(const FInternetAddr& InAddress, FTsRepEndpointKey& OutKey, bool bAllowLoopback = false);
	/** Numeric host literal only; ports are supplied separately and scoped IPv6 requires a numeric interface ID. */
	static bool Parse(const FString& Text, int32 InPort, FTsRepEndpointKey& OutKey, bool bAllowLoopback = false);

	friend bool operator==(const FTsRepEndpointKey& A, const FTsRepEndpointKey& B)
	{
		return A.Family == B.Family && A.ScopeId == B.ScopeId && A.Port == B.Port && A.Address == B.Address;
	}
};

FORCEINLINE uint32 GetTypeHash(const FTsRepEndpointKey& Key)
{
	uint32 Hash = HashCombine(::GetTypeHash(Key.Family), ::GetTypeHash(Key.Port));
	Hash = HashCombine(Hash, ::GetTypeHash(Key.ScopeId));
	for (const uint8 Byte : Key.Address)
	{
		Hash = HashCombine(Hash, ::GetTypeHash(Byte));
	}
	return Hash;
}
