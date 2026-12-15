// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

namespace TsRepIdleAck
{
	// Only an empty, loss-free receive may start or extend an ACK-only
	// burst. Never let a later empty receive mask a time-sensitive bunch.
	inline bool IsIdle(bool bPending, bool bAlreadyIdle, bool bReceivedPacket, bool bReceivedBunch, bool bLoss)
	{
		return (!bPending || bAlreadyIdle) && bReceivedPacket && !bReceivedBunch && !bLoss;
	}

	inline bool CanWait(bool bIdle, bool bHasOutput, bool bForced, double SinceSend, double Interval)
	{
		return bIdle && !bHasOutput && !bForced && SinceSend >= 0 && SinceSend < Interval;
	}
}
