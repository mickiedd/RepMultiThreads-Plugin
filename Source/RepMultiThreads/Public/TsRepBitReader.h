// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "CoreMinimal.h"
#include "Serialization/BitReader.h"

/**
 * FTsRepBitReader
 *
 * FBitReader derivative that optionally captures a human-readable debug trace of
 * the deserialization performed by FTsRepArchive::SerializeFromReader.
 *
 * When bHasDebugInfo is true, SerializeFromReader appends per-property info into
 * DebugInfo so callers can inspect exactly what was read from the wire without
 * having to enable the global verbose UE_LOG path. When false, the reader
 * behaves identically to a plain FBitReader and DebugInfo stays empty.
 */
struct FTsRepBitReader : public FBitReader
{
public:
	/** True when the caller wants SerializeFromReader to record debug info. */
	bool bHasDebugInfo = false;

	/** Accumulated debug trace. Only populated when bHasDebugInfo is true. */
	FString DebugInfo;

	/** Constructs the reader over the given bit buffer. */
	FTsRepBitReader(const uint8* Src = nullptr, int64 CountBits = 0, bool bInHasDebugInfo = false)
		: FBitReader(Src, CountBits)
		, bHasDebugInfo(bInHasDebugInfo)
	{
	}

	/** Enable/disable debug capture at runtime (can be toggled before calling SerializeFromReader). */
	void SetHasDebugInfo(bool bInHasDebugInfo) { bHasDebugInfo = bInHasDebugInfo; }

	/** Returns true if debug capture is enabled. */
	bool HasDebugInfo() const { return bHasDebugInfo; }

	/**
	 * Appends one line of debug info to DebugInfo.
	 * No-op when bHasDebugInfo is false, so the hot path pays nothing when capture is off.
	 */
	void AppendDebugInfo(const FString& Line)
	{
		if (bHasDebugInfo)
		{
			if (DebugInfo.Len() > 0)
			{
				DebugInfo += TEXT(" ");
			}
			DebugInfo += Line;
		}
	}

	/** Clears the accumulated debug trace (does not touch the underlying bit buffer). */
	void ResetDebugInfo() { DebugInfo.Reset(); }
};
