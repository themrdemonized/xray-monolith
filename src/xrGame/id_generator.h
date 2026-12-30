////////////////////////////////////////////////////////////////////////////
//	Module 		: id_generator.h
//	Created 	: 28.08.2003
//  Modified 	: 28.08.2003
//	Author		: Dmitriy Iassenev and Oles' Shyshkovtsov
//	Description : ID generation class template
////////////////////////////////////////////////////////////////////////////

#pragma once

#include "../xrCore/object_id.h"

// Materialize only the 256-ID blocks that are needed. Keep the original
// oldest-free-block preference without allocating the entire 32-bit domain.
class CObjectIDGenerator
{
    struct Block
    {
        u8 free_ids[256];
        u16 count = 0;
        u32 time = 0;
    };
    xr_map<u32, Block> m_blocks;
    xr_set<std::pair<u64, u32>> m_available; // legacy domain first, then last release time
    xr_object_id m_limit;
    u32 m_next_block = 0;
    u32 m_used = 0;
    struct RetiredID
    {
        u32 time;
        u32 frame;
        const void* owner; // surviving ALife object, allowed to keep its identity
    };
    xr_map<xr_object_id, RetiredID> m_retired;

    static u64 priority(u32 index, u32 time)
    {
        return (u64(index > LEGACY_OBJECT_ID_MAX / 256) << 32) | time;
    }

    Block& add_block(u32 index)
    {
        auto result = m_blocks.emplace(index, Block{});
        R_ASSERT2(result.second, "Object ID block already exists");
        Block& block = result.first->second;
        for (int offset = 255; offset >= 0; --offset)
        {
            const u64 id = u64(index) * 256 + offset;
            if (id <= m_limit && id != INVALID_OBJECT_ID)
                block.free_ids[block.count++] = u8(offset);
        }
        if (block.count)
            m_available.emplace(priority(index, block.time), index);
        return block;
    }

public:
    explicit CObjectIDGenerator(xr_object_id limit = LEGACY_OBJECT_ID_MAX) : m_limit(limit)
    {
        R_ASSERT2(valid_object_id_value(limit), "Invalid object ID limit");
    }

    void reset()
    {
        m_blocks.clear();
        m_available.clear();
        m_next_block = 0;
        m_used = 0;
        m_retired.clear();
    }

    void set_limit(xr_object_id limit)
    {
        R_ASSERT2(!m_used && m_blocks.empty(), "Cannot change an active object ID domain");
        R_ASSERT2(valid_object_id_value(limit), "Invalid object ID limit");
        m_limit = limit;
    }

    xr_object_id limit() const
    {
        return m_limit;
    }
    u32 used() const
    {
        return m_used;
    }
    u32 retired() const
    {
        return u32(m_retired.size());
    }
    u64 capacity() const
    {
        return u64(m_limit) + 1 - (m_limit >= INVALID_OBJECT_ID ? 1 : 0);
    }
    u32 free_count() const
    {
        return u32(capacity() - used());
    }

    // Retired IDs remain allocated until the client has drained old work and
    // destroyed its object. They are unavailable even to explicit reservations.
    void retire(xr_object_id id, u32 time, u32 frame, const void* owner = nullptr)
    {
        R_ASSERT2(valid_object_id_value(id) && id <= m_limit, "Retired object ID is out of range");
        auto found = m_blocks.find(id / 256);
        R_ASSERT2(found != m_blocks.end(), "Retired object ID was never allocated");
        const Block& block = found->second;
        R_ASSERT2(std::find(block.free_ids, block.free_ids + block.count, u8(id % 256)) == block.free_ids + block.count,
                  "Retired object ID was already released");
        const auto result = m_retired.emplace(id, RetiredID{time, frame, owner});
        R_ASSERT2(result.second, "Object ID retired twice");
    }

    bool keep_retired(xr_object_id id, const void* owner)
    {
        auto found = m_retired.find(id);
        if (found == m_retired.end())
            return false;
        R_ASSERT2(owner && found->second.owner == owner, "Object ID still belongs to a retired object");
        m_retired.erase(found);
        return true;
    }

    template <typename CanRelease>
    void release_retired(u32 frame, CanRelease can_release)
    {
        for (auto it = m_retired.begin(); it != m_retired.end();)
        {
            // Do not recycle identities retired by callbacks in this same frame.
            // The queue/lifetime checks, rather than a wall-clock timeout, decide safety.
            // A surviving ALife object owns its reservation until it rebinds or
            // the whole world is reset, even if its client copy is already gone.
            if (it->second.owner || it->second.frame == frame || !can_release(it->first))
            {
                ++it;
                continue;
            }
            const xr_object_id id = it->first;
            const u32 time = it->second.time;
            it = m_retired.erase(it);
            vfFreeID(id, time);
        }
    }

    xr_object_id tfGetID(xr_object_id requested = INVALID_OBJECT_ID)
    {
        u32 index;
        if (requested != INVALID_OBJECT_ID)
        {
            R_ASSERT2(m_retired.find(requested) == m_retired.end(), "Requested object ID is waiting for client cleanup");
            R_ASSERT2(valid_object_id_value(requested) && requested <= m_limit, "Requested object ID is out of range");
            index = requested / 256;
        }
        else
        {
            // A sparse high-ID reservation must not make automatic allocations
            // skip the still-unused legacy blocks.
            while (m_next_block <= m_limit / 256 && m_blocks.find(m_next_block) != m_blocks.end())
                ++m_next_block;
            if (m_available.empty() || (m_next_block <= LEGACY_OBJECT_ID_MAX / 256 &&
                                        m_next_block <= m_limit / 256 && m_available.begin()->first > 0))
            {
                R_ASSERT2(m_next_block <= m_limit / 256, "Not enough object IDs");
                add_block(m_next_block++);
            }
            index = m_available.begin()->second;
        }

        auto found = m_blocks.find(index);
        Block& block = found == m_blocks.end() ? add_block(index) : found->second;
        R_ASSERT2(block.count, "Requested object ID has already been used");
        u8* slot = block.free_ids + block.count - 1;
        if (requested != INVALID_OBJECT_ID)
        {
            slot = std::find(block.free_ids, block.free_ids + block.count, u8(requested % 256));
            R_ASSERT2(slot != block.free_ids + block.count, "Requested object ID has already been used");
        }
        const xr_object_id id = index * 256 + *slot;
        *slot = block.free_ids[--block.count];
        if (!block.count)
            m_available.erase(std::make_pair(priority(index, block.time), index));
        ++m_used;
        return id;
    }

    void vfFreeID(xr_object_id id, u32 time)
    {
        R_ASSERT2(m_retired.find(id) == m_retired.end(), "Cannot release an object ID before client cleanup");
        R_ASSERT2(valid_object_id_value(id) && id <= m_limit, "Released object ID is out of range");
        auto found = m_blocks.find(id / 256);
        R_ASSERT2(found != m_blocks.end(), "Released object ID was never allocated");
        Block& block = found->second;
        const u8 offset = u8(id % 256);
        R_ASSERT2(std::find(block.free_ids, block.free_ids + block.count, offset) == block.free_ids + block.count,
                  "Object ID released twice");
        R_ASSERT2(m_used && block.count < 256, "Invalid object ID allocation state");
        if (block.count)
            m_available.erase(std::make_pair(priority(id / 256, block.time), id / 256));
        block.free_ids[block.count++] = offset;
        block.time = time;
        m_available.emplace(priority(id / 256, block.time), id / 256);
        --m_used;
    }
};

template <
    typename TIME_ID,
    typename TYPE_ID,
    typename VALUE_ID,
    typename BLOCK_ID,
    typename CHUNK_ID,
    VALUE_ID tMinValue,
    VALUE_ID tMaxValue,
    CHUNK_ID tBlockSize,
    VALUE_ID tInvalidValueID = tMaxValue,
    TIME_ID tStartTime = 0>
class CID_Generator
{
private:
    struct SID_Block
    {
        CHUNK_ID m_tCount;
        TIME_ID m_tTimeID;
        TYPE_ID m_tpIDs[tBlockSize];

        IC SID_Block() : m_tCount(0)
        {
        }

        IC bool operator<(const SID_Block& b) const
        {
            return (m_tCount && ((m_tTimeID < b.m_tTimeID) || !b.m_tCount));
        }
    };

private:
    enum
    {
        m_tBlockCount = u32(tMaxValue - tMinValue) / tBlockSize + 1,
    };

private:
    u32 m_available_count;
    SID_Block m_tppBlocks[m_tBlockCount];

private:
    IC BLOCK_ID tfGetBlockByValue(VALUE_ID tValueID)
    {
        BLOCK_ID l_tBlockID = BLOCK_ID((tValueID - tMinValue) / tBlockSize);
        R_ASSERT2(l_tBlockID < m_tBlockCount, "Requesting ID is invalid!");
        return (l_tBlockID);
    }

    IC VALUE_ID tfGetFromBlock(SID_Block& l_tID_Block, VALUE_ID tValueID)
    {
        VERIFY(l_tID_Block.m_tCount);
        BLOCK_ID l_tBlockID = BLOCK_ID(&l_tID_Block - m_tppBlocks);

        if (l_tID_Block.m_tCount == 1)
        {
            --m_available_count;
            VERIFY(m_available_count >= 0);
        }

        if (tInvalidValueID == tValueID)
            return (VALUE_ID(l_tID_Block.m_tpIDs[--l_tID_Block.m_tCount]) + l_tBlockID * tBlockSize + tMinValue);

        TYPE_ID* l_tpBlockID = std::find(l_tID_Block.m_tpIDs, l_tID_Block.m_tpIDs + l_tID_Block.m_tCount,
                                         TYPE_ID((tValueID - tMinValue) % tBlockSize));
        R_ASSERT2(l_tID_Block.m_tpIDs + l_tID_Block.m_tCount != l_tpBlockID, "Requesting ID has already been used!");
        *l_tpBlockID = *(l_tID_Block.m_tpIDs + --l_tID_Block.m_tCount);
        return (tValueID);
    }

public:
    IC CID_Generator()
    {
        m_available_count = 0;
        for (VALUE_ID i = tMinValue;; ++i)
        {
            vfFreeID(i, tStartTime);
            if (i >= tMaxValue)
                break;
        }
        VERIFY(m_available_count == m_tBlockCount);
        for (u32 j = 0; j < m_tBlockCount; ++j)
            std::reverse(m_tppBlocks[j].m_tpIDs, m_tppBlocks[j].m_tpIDs + m_tppBlocks[j].m_tCount);
    }

    IC u32 free_count() const
    {
        u32 result = 0;
        for (u32 j = 0; j < m_tBlockCount; ++j)
            result += m_tppBlocks[j].m_tCount;
        return (result);
    }

    IC VALUE_ID tfGetID(VALUE_ID tValueID = tInvalidValueID)
    {
        if (tInvalidValueID != tValueID)
            return (tfGetFromBlock(m_tppBlocks[tfGetBlockByValue(tValueID)], tValueID));

        R_ASSERT2(m_available_count, "Not enough IDs");
        SID_Block* I = std::min_element(m_tppBlocks, m_tppBlocks + m_tBlockCount);
        VERIFY(I != m_tppBlocks + m_tBlockCount);
        return (tfGetFromBlock(*I, tValueID));
    }

    IC void vfFreeID(VALUE_ID tValueID, TIME_ID tTimeID)
    {
        BLOCK_ID l_tBlockID = tfGetBlockByValue(tValueID);
        SID_Block& l_tID_Block = m_tppBlocks[l_tBlockID];

        VERIFY(l_tID_Block.m_tCount < tBlockSize);

        if (!l_tID_Block.m_tCount)
        {
            ++m_available_count;
            VERIFY(m_available_count <= m_tBlockCount);
        }

#ifdef DEBUG
        TYPE_ID* l_tpBlockID = std::find(l_tID_Block.m_tpIDs, l_tID_Block.m_tpIDs + l_tID_Block.m_tCount, TYPE_ID((tValueID - tMinValue) % tBlockSize));
        VERIFY(l_tpBlockID == l_tID_Block.m_tpIDs + l_tID_Block.m_tCount);
#endif
        l_tID_Block.m_tpIDs[l_tID_Block.m_tCount++] = TYPE_ID((tValueID - tMinValue) % tBlockSize);
        l_tID_Block.m_tTimeID = tTimeID;
    }
};
