// Copyright 2026 Mickie Zhou. All Rights Reserved.
// Copyright Epic Games, Inc. All Rights Reserved.
// Template function implementations for TsRepThread.h
// This file must be included AFTER FTsRep is fully defined

#pragma once

// Template function implementations
template<typename T1>
inline void PushCommonPendingDataWith1Params(const ECommonPendingDataType ClientMsgType, const T1 & Param1, const ETsRepFunType RepFunType)
{
	// 1. Use static buffer to avoid repeated allocations
	static thread_local FTsRepWriter HelperTsRepWriter;

	// 2. Reserve estimated size if known at compile time
	// If T1 has a known size, consider: HelperTsRepWriter.Reserve(sizeof(T1))

	// 3. Reset without deallocating
	HelperTsRepWriter.Reset();

	// 4. Write data
	HelperTsRepWriter << Param1;

	// 5. Get thread once
	auto* Thread = FTsRep::Thread()[RepFunType];
	if (LIKELY(Thread != nullptr)) {
		Thread->PushCommonPendingData(ClientMsgType, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
	}
}

template<typename T1, typename T2>
inline void PushCommonPendingDataWith2Params(const ECommonPendingDataType ClientMsgType, const T1 & Param1, const T2 & Param2, const ETsRepFunType RepFunType)
{
	// 1. Use static buffer to avoid repeated allocations
	static thread_local FTsRepWriter HelperTsRepWriter;

	// 2. Reserve estimated size if known at compile time
	// If T1 has a known size, consider: HelperTsRepWriter.Reserve(sizeof(T1))

	// 3. Reset without deallocating
	HelperTsRepWriter.Reset();

	// 4. Write data
	HelperTsRepWriter << Param1;
	HelperTsRepWriter << Param2;

	// 5. Get thread once
	auto* Thread = FTsRep::Thread()[RepFunType];
	if (LIKELY(Thread != nullptr)) {
		Thread->PushCommonPendingData(ClientMsgType, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
	}
}

template<typename T1, typename T2, typename T3>
void RouterPushCommonPendingDataWith3Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3)
{
	// 1. Use static buffer to avoid repeated allocations
	static thread_local FTsRepWriter HelperTsRepWriter;
	// 2. Reserve estimated size if known at compile time
	// If T1 has a known size, consider: HelperTsRepWriter.Reserve(sizeof(T1))
	// 3. Reset without deallocating
	HelperTsRepWriter.Reset();
	// 4. Write data
	HelperTsRepWriter << Param1;
	HelperTsRepWriter << Param2;
	HelperTsRepWriter << Param3;
	// 5. Get thread once
	auto* Thread = FTsRep::Thread()[ERepFun_Variables];
	if (LIKELY(Thread != nullptr)) {
		Thread->RouterPushCommonPendingData(ClientMsgType, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
	}
}

template<typename T1, typename T2, typename T3>
void PushCommonPendingDataWith3Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const ETsRepFunType RepFunType)
{
	// 1. Use static buffer to avoid repeated allocations
	static thread_local FTsRepWriter HelperTsRepWriter;

	// 2. Reserve estimated size if known at compile time
	// If T1 has a known size, consider: HelperTsRepWriter.Reserve(sizeof(T1))

	// 3. Reset without deallocating
	HelperTsRepWriter.Reset();

	// 4. Write data
	HelperTsRepWriter << Param1;
	HelperTsRepWriter << Param2;
	HelperTsRepWriter << Param3;

	// 5. Get thread once
	auto* Thread = FTsRep::Thread()[RepFunType];
	if (LIKELY(Thread != nullptr)) {
		Thread->PushCommonPendingData(ClientMsgType, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
	}
}

template<typename T1, typename T2, typename T3, typename T4>
void RouterPushCommonPendingDataWith4Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const T4& Param4)
{
	// 1. Use static buffer to avoid repeated allocations
	static thread_local FTsRepWriter HelperTsRepWriter;
	// 2. Reserve estimated size if known at compile time
	// If T1 has a known size, consider: HelperTsRepWriter.Reserve(sizeof(T1))
	// 3. Reset without deallocating
	HelperTsRepWriter.Reset();
	// 4. Write data
	HelperTsRepWriter << Param1;
	HelperTsRepWriter << Param2;
	HelperTsRepWriter << Param3;
	HelperTsRepWriter << Param4;
	// 5. Get thread once
	auto* Thread = FTsRep::Thread()[ERepFun_Variables];
	if (LIKELY(Thread != nullptr)) {
		Thread->RouterPushCommonPendingData(ClientMsgType, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
	}
}

template<typename T1, typename T2, typename T3, typename T4>
void PushCommonPendingDataWith4Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const T4& Param4, const ETsRepFunType RepFunType)
{
	// 1. Use static buffer to avoid repeated allocations
	static thread_local FTsRepWriter HelperTsRepWriter;

	// 2. Reserve estimated size if known at compile time
	// If T1 has a known size, consider: HelperTsRepWriter.Reserve(sizeof(T1))

	// 3. Reset without deallocating
	HelperTsRepWriter.Reset();

	// 4. Write data
	HelperTsRepWriter << Param1;
	HelperTsRepWriter << Param2;
	HelperTsRepWriter << Param3;
	HelperTsRepWriter << Param4;

	// 5. Get thread once
	auto* Thread = FTsRep::Thread()[RepFunType];
	if (LIKELY(Thread != nullptr)) {
		Thread->PushCommonPendingData(ClientMsgType, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
	}
}

template<typename T1, typename T2, typename T3, typename T4, typename T5>
void PushCommonPendingDataWith5Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const T4& Param4, const T5& Param5, const ETsRepFunType RepFunType)
{
	// 1. Use static buffer to avoid repeated allocations
	static thread_local FTsRepWriter HelperTsRepWriter;

	// 2. Reserve estimated size if known at compile time
	// If T1 has a known size, consider: HelperTsRepWriter.Reserve(sizeof(T1))

	// 3. Reset without deallocating
	HelperTsRepWriter.Reset();

	// 4. Write data
	HelperTsRepWriter << Param1;
	HelperTsRepWriter << Param2;
	HelperTsRepWriter << Param3;
	HelperTsRepWriter << Param4;
	HelperTsRepWriter << Param5;

	// 5. Get thread once
	auto* Thread = FTsRep::Thread()[RepFunType];
	if (LIKELY(Thread != nullptr)) {
		Thread->PushCommonPendingData(ClientMsgType, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
	}
}

template<typename T1, typename T2, typename T3, typename T4, typename T5, typename T6>
void PushCommonPendingDataWith6Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const T4& Param4, const T5& Param5, const T6& Param6, const ETsRepFunType RepFunType)
{
	// 1. Use static buffer to avoid repeated allocations
	static thread_local FTsRepWriter HelperTsRepWriter;

	// 2. Reserve estimated size if known at compile time
	// If T1 has a known size, consider: HelperTsRepWriter.Reserve(sizeof(T1))

	// 3. Reset without deallocating
	HelperTsRepWriter.Reset();

	// 4. Write data
	HelperTsRepWriter << Param1;
	HelperTsRepWriter << Param2;
	HelperTsRepWriter << Param3;
	HelperTsRepWriter << Param4;
	HelperTsRepWriter << Param5;
	HelperTsRepWriter << Param6;

	// 5. Get thread once
	auto* Thread = FTsRep::Thread()[RepFunType];
	if (LIKELY(Thread != nullptr)) {
		Thread->PushCommonPendingData(ClientMsgType, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
	}
}

template<typename T1, typename T2, typename T3, typename T4, typename T5>
void RouterPushCommonPendingDataWith5Params(const ECommonPendingDataType ClientMsgType, const T1& Param1, const T2& Param2, const T3& Param3, const T4& Param4, const T5& Param5)
{
	// 1. Use static buffer to avoid repeated allocations
	static thread_local FTsRepWriter HelperTsRepWriter;

	// 2. Reserve estimated size if known at compile time
	// If T1 has a known size, consider: HelperTsRepWriter.Reserve(sizeof(T1))

	// 3. Reset without deallocating
	HelperTsRepWriter.Reset();

	// 4. Write data
	HelperTsRepWriter << Param1;
	HelperTsRepWriter << Param2;
	HelperTsRepWriter << Param3;
	HelperTsRepWriter << Param4;
	HelperTsRepWriter << Param5;

	// 5. Get thread once
	auto* Thread = FTsRep::Thread()[ERepFun_Variables];
	if (LIKELY(Thread != nullptr)) {
		Thread->RouterPushCommonPendingData(ClientMsgType, HelperTsRepWriter.GetData(), HelperTsRepWriter.GetDataSize());
	}
}
