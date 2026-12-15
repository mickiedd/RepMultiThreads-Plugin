#pragma once

#include "Compression/lz4.h"
#include "TsRepThread.h"
#include "TsRepWireCompat.h"

// The existing full-packet header and CRC cover the bytes sent on the wire.
// A negotiated block starts with a reserved raw type, the little-endian size of
// the original bunch stream and one independent LZ4 block. No packet history
// or dictionary is shared between datagrams, players or sessions.
namespace TsRepPacketCompression
{
	constexpr uint8 Marker = 0xff;
	static_assert(static_cast<uint8>(EServerRawDataType::DataType_Max) < Marker);
	constexpr SIZE_T HeaderBytes = 3;
	constexpr SIZE_T MaxPayloadBytes = TS_REP_MAX_BUFFER_SIZE - 1 - TsRepSendingDataPolicy::MaxLivePacketHeaderBytes;
	static_assert(MaxPayloadBytes <= MAX_uint16);
	constexpr SIZE_T MinPayloadBytes = 160;
	constexpr SIZE_T MinSavings = 16;

	struct FBlock
	{
		uint8 Data[MaxPayloadBytes];
	};

	inline bool IsEncoded(const void* Payload, SIZE_T Bytes)
	{
		return Payload && Bytes && static_cast<const uint8*>(Payload)[0] == Marker;
	}

	// Restrict the destination to a profitable result. LZ4 returns zero if
	// the output cannot fit, in which case the sender keeps the original bytes.
	inline SIZE_T Encode(uint64 ClientFeatureBits, const void* Payload, SIZE_T Bytes, FBlock& Out)
	{
		if (!(ClientFeatureBits & TsRepWireCompat::TsRepFeature_LZ4Bunches) ||
			!Payload || Bytes < MinPayloadBytes || Bytes > MaxPayloadBytes || IsEncoded(Payload, Bytes))
		{
			return 0;
		}
		const int32 CompressedBytes = LZ4_compress_default(static_cast<const char*>(Payload),
			reinterpret_cast<char*>(Out.Data + HeaderBytes), static_cast<int32>(Bytes),
			static_cast<int32>(Bytes - HeaderBytes - MinSavings));
		if (CompressedBytes <= 0) return 0;
		Out.Data[0] = Marker;
		Out.Data[1] = static_cast<uint8>(Bytes);
		Out.Data[2] = static_cast<uint8>(Bytes >> 8);
		return HeaderBytes + CompressedBytes;
	}

	inline SIZE_T Decode(const void* Payload, SIZE_T Bytes, FBlock& Out)
	{
		if (Bytes <= HeaderBytes || Bytes > MaxPayloadBytes || !IsEncoded(Payload, Bytes)) return 0;
		const uint8* Input = static_cast<const uint8*>(Payload);
		const int32 Expected = Input[1] | (int32(Input[2]) << 8);
		if (Expected > static_cast<int32>(MaxPayloadBytes) || Expected <= static_cast<int32>(Bytes)) return 0;
		const int32 Actual = LZ4_decompress_safe(reinterpret_cast<const char*>(Input + HeaderBytes),
			reinterpret_cast<char*>(Out.Data), static_cast<int32>(Bytes - HeaderBytes), Expected);
		return Actual == Expected && Out.Data[0] != Marker ? static_cast<SIZE_T>(Actual) : 0;
	}
}
