// Copyright 2026 Mickie Zhou. All Rights Reserved.

#pragma once

struct FTsRepWriter;
struct FTsRepReader;

// Interface for serializable network data
struct ISerializableNetData
{
    virtual ~ISerializableNetData() = default;
    virtual void Write(FTsRepWriter& Writer) const = 0;
    virtual void Read(FTsRepReader& Reader) = 0;
};
