// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

#include "Compression/lz4.h"
#include "RepUtils.h"
#include "TsRepThread.h"
#include "TsRepWireCompat.h"

// The existing full-packet header and CRC cover the bytes sent on the wire.
// A negotiated block starts with a reserved raw type, the little-endian size of
// the original bunch stream, an optional stride byte and one LZ4 block. No packet history
// or dictionary is shared between datagrams, players or sessions.
namespace TsRepPacketCompression
{
	constexpr uint8 Marker = 0xff;
	constexpr uint8 ShuffledMarker = 0xfe;
	static_assert(static_cast<uint8>(EServerRawDataType::DataType_Max) < ShuffledMarker);
	constexpr SIZE_T HeaderBytes = 3;
	constexpr SIZE_T ShuffledHeaderBytes = HeaderBytes + 1;
	// A bunch needs at least four bytes. Stride 2 instead carries a count
	// followed by the byte width of each row, including the bunch header.
	constexpr uint8 VariableRows = 2;
	constexpr SIZE_T MaxPayloadBytes = TS_REP_MAX_BUFFER_SIZE - 1 - TsRepSendingDataPolicy::MaxLivePacketHeaderBytes;
	static_assert(MaxPayloadBytes <= MAX_uint16);
	constexpr SIZE_T MinPayloadBytes = 64;
	constexpr SIZE_T MinSavings = 16;

	struct FBlock
	{
		uint8 Data[MaxPayloadBytes];
	};

	inline bool IsEncoded(const void* Payload, SIZE_T Bytes)
	{
		return Payload && Bytes && static_cast<const uint8*>(Payload)[0] >= ShuffledMarker;
	}

	// The first item can be a different type (e.g. an RPC before a property
	// batch). Inspect at most four actual bunch headers, including raw IDs.
	inline uint8 FindStride(const uint8* Data, SIZE_T Bytes)
	{
		constexpr SIZE_T Prefix = sizeof(EServerRawDataType) + sizeof(uint16);
		SIZE_T Previous = 0;
		EServerRawDataType PreviousType = EServerRawDataType::DataType_None;
		for (int32 Index = 0; Index < 4 && Bytes >= Prefix; ++Index)
		{
			const auto Type = static_cast<EServerRawDataType>(Data[0]);
			if (Type <= EServerRawDataType::DataType_None || Type >= EServerRawDataType::DataType_Max) return 0;
			uint16 BodyBytes;
			FMemory::Memcpy(&BodyBytes, Data + sizeof(Type), sizeof(BodyBytes));
			const SIZE_T Row = TsRepSendingDataPolicy::BunchHeaderBytes(FTsRepUtils::IsReliableType(Type)) + BodyBytes;
			if (!BodyBytes || Row > Bytes) return 0;
			if (Row == Previous && Type == PreviousType && Row <= MAX_uint8) return static_cast<uint8>(Row);
			Previous = Row;
			PreviousType = Type;
			Data += Row;
			Bytes -= Row;
		}
		return 0;
	}

	struct FRows
	{
		static constexpr int32 Limit = 64;
		uint16 Offset[Limit];
		uint8 Width[Limit];
		int32 Count = 0;
		int32 Widest = 0;

		// Bound even hostile ragged matrices to two visits per byte on average.
		bool Build(const uint8* Data, SIZE_T Bytes, const uint8* Table = nullptr, int32 TableCount = 0)
		{
			SIZE_T Pos = 0;
			while (Pos < Bytes && Count < Limit)
			{
				SIZE_T Row;
				if (Table)
				{
					if (Count >= TableCount) return false;
					Row = Table[Count];
				}
				else
				{
					if (Bytes - Pos < 3) return false;
					const auto Type = static_cast<EServerRawDataType>(Data[Pos]);
					if (Type <= EServerRawDataType::DataType_None || Type >= EServerRawDataType::DataType_Max) return false;
					uint16 Body;
					FMemory::Memcpy(&Body, Data + Pos + 1, sizeof(Body));
					if (!Body) return false;
					Row = TsRepSendingDataPolicy::BunchHeaderBytes(FTsRepUtils::IsReliableType(Type)) + Body;
				}
				if (Row < 4 || Row > MAX_uint8 || Row > Bytes - Pos) return false;
				Offset[Count] = static_cast<uint16>(Pos);
				Width[Count++] = static_cast<uint8>(Row);
				Widest = FMath::Max(Widest, int32(Row));
				Pos += Row;
			}
			return Pos == Bytes && Count >= 3 && (!Table || Count == TableCount) && SIZE_T(Count * Widest) <= 2 * Bytes;
		}

		template<bool bRestore>
		void TransformRows(const uint8* Source, uint8* Destination) const
		{
			FMemory::Memcpy(Destination, Source, Width[0]);
			int32 Cursor = Width[0];
			for (int32 Col = 0; Col < Widest; ++Col)
			{
				uint8 Last = Col < Width[0] ? Source[Col] : 0;
				for (int32 Row = 1; Row < Count; ++Row)
				{
					if (Col >= Width[Row]) continue;
					const int32 At = Offset[Row] + Col;
					if constexpr (bRestore)
					{
						Last = uint8(Last + Source[Cursor++]);
						Destination[At] = Last;
					}
					else
					{
						const uint8 Current = Source[At];
						Destination[Cursor++] = uint8(Current - Last);
						Last = Current;
					}
				}
			}
		}
	};

	// Keep the first row verbatim, then store byte differences in column
	// order. Repeated schema bytes become a single zero run. The last row
	// may be partial. Each input byte has exactly one output position.
	template<bool bRestore>
	inline void Transform(const uint8* Source, uint8* Destination, int32 Bytes, int32 Stride)
	{
		FMemory::Memcpy(Destination, Source, Stride);
		int32 Cursor = Stride;
		for (int32 Column = 0; Column < Stride; ++Column)
		{
			uint8 Last = Source[Column];
			for (int32 Offset = Column + Stride; Offset < Bytes; Offset += Stride)
			{
				if constexpr (bRestore)
				{
					Last = static_cast<uint8>(Last + Source[Cursor++]);
					Destination[Offset] = Last;
				}
				else
				{
					const uint8 Current = Source[Offset];
					Destination[Cursor++] = static_cast<uint8>(Current - Last);
					Last = Current;
				}
			}
		}
		checkSlow(Cursor == Bytes);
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
		const auto* Input = static_cast<const uint8*>(Payload);
		uint8 Stride = 0;
		SIZE_T Prefix = HeaderBytes;
		FBlock Shuffled;
		FRows Rows;
		if ((ClientFeatureBits & TsRepWireCompat::TsRepFeature_ShuffledBunches) && Rows.Build(Input, Bytes))
		{
			// A lone different leading control frame does not change the period.
			Stride = Rows.Width[1];
			for (int32 Row = 2; Row < Rows.Count; ++Row)
				if (Rows.Width[Row] != Stride) { Stride = VariableRows; break; }
			Prefix = ShuffledHeaderBytes;
			if (Stride == VariableRows || FindStride(Input, Bytes) != Stride)
			{
				Stride = VariableRows;
				Out.Data[Prefix++] = static_cast<uint8>(Rows.Count);
				FMemory::Memcpy(Out.Data + Prefix, Rows.Width, Rows.Count);
				Prefix += Rows.Count;
				Rows.TransformRows<false>(Input, Shuffled.Data);
			}
			else
			{
				Transform<false>(Input, Shuffled.Data, static_cast<int32>(Bytes), Stride);
			}
			Input = Shuffled.Data;
		}
		if (Prefix + MinSavings >= Bytes) return 0;
		const int32 CompressedBytes = LZ4_compress_default(reinterpret_cast<const char*>(Input),
			reinterpret_cast<char*>(Out.Data + Prefix), static_cast<int32>(Bytes),
			static_cast<int32>(Bytes - Prefix - MinSavings));
		if (CompressedBytes <= 0) return 0;
		Out.Data[0] = Stride ? ShuffledMarker : Marker;
		Out.Data[1] = static_cast<uint8>(Bytes);
		Out.Data[2] = static_cast<uint8>(Bytes >> 8);
		if (Stride) Out.Data[3] = Stride;
		return Prefix + CompressedBytes;
	}

	inline SIZE_T Decode(const void* Payload, SIZE_T Bytes, FBlock& Out)
	{
		if (Bytes <= HeaderBytes || Bytes > MaxPayloadBytes || !IsEncoded(Payload, Bytes)) return 0;
		const uint8* Input = static_cast<const uint8*>(Payload);
		const int32 Expected = Input[1] | (int32(Input[2]) << 8);
		if (Expected > static_cast<int32>(MaxPayloadBytes) || Expected <= static_cast<int32>(Bytes)) return 0;
		const bool bShuffled = Input[0] == ShuffledMarker;
		SIZE_T Prefix = bShuffled ? ShuffledHeaderBytes : HeaderBytes;
		if (Bytes <= Prefix) return 0;
		const uint8 Stride = bShuffled ? Input[3] : 0;
		FRows Rows;
		if (Stride == VariableRows)
		{
			const int32 Count = Input[Prefix++];
			if (Count < 3 || Count > FRows::Limit || Prefix + Count >= Bytes ||
				!Rows.Build(nullptr, Expected, Input + Prefix, Count)) return 0;
			Prefix += Count;
		}
		else if (bShuffled && (Stride < 4 || 2 * Stride > Expected)) return 0;
		FBlock Shuffled;
		uint8* Expanded = bShuffled ? Shuffled.Data : Out.Data;
		const int32 Actual = LZ4_decompress_safe(reinterpret_cast<const char*>(Input + Prefix),
			reinterpret_cast<char*>(Expanded), static_cast<int32>(Bytes - Prefix), Expected);
		if (Actual != Expected || IsEncoded(Expanded, Actual)) return 0;
		if (Stride == VariableRows)
		{
			Rows.TransformRows<true>(Expanded, Out.Data);
			FRows Parsed;
			if (!Parsed.Build(Out.Data, Actual) || Parsed.Count != Rows.Count ||
				FMemory::Memcmp(Parsed.Width, Rows.Width, Rows.Count) != 0) return 0;
		}
		else if (bShuffled)
		{
			Transform<true>(Expanded, Out.Data, Actual, Stride);
			if (FindStride(Out.Data, Actual) != Stride) return 0;
		}
		return static_cast<SIZE_T>(Actual);
	}
}
