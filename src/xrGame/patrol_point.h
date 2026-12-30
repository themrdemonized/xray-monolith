////////////////////////////////////////////////////////////////////////////
//	Module 		: patrol_point.h
//	Created 	: 15.06.2004
//  Modified 	: 15.06.2004
//	Author		: Dmitriy Iassenev
//	Description : Patrol point
////////////////////////////////////////////////////////////////////////////

#pragma once

class CPatrolPath;
class CLevelGraph;
class CGameLevelCrossTable;
class CGameGraph;

#include "object_interfaces.h"
#include "game_graph_space.h"

class CPatrolPoint : public IPureSerializeObject<IReader, IWriter>
{
    friend class CPatrolPathStorage;

protected:
    shared_str m_name;
    // a point with no flags key and no vertex yet reads 0 and invalid ids
    Fvector m_position{};
    u32 m_flags = 0;
    u32 m_level_vertex_id = u32(-1);
    GameGraph::_GRAPH_ID m_game_vertex_id = GameGraph::_GRAPH_ID(-1);
    // ids came from the nearest game vertex of the level, not from the AI map; fixed by resolve()
    bool m_approximate;

protected:
#ifdef DEBUG
    bool m_initialized;
    const CPatrolPath* m_path;
#endif

private:
    IC void correct_position(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross,
                             const CGameGraph* game_graph);
#ifdef DEBUG
    void verify_vertex_id(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross, const CGameGraph* game_graph) const;
#endif

public:
    CPatrolPoint(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross, const CGameGraph* game_graph, const CPatrolPath* path, const Fvector& position, u32 level_vertex_id, u32 flags, shared_str name);
    CPatrolPoint(const CPatrolPath* path = 0);
    virtual void load(IReader& stream);
    virtual void save(IWriter& stream);
    CPatrolPoint& load_raw(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross, const CGameGraph* game_graph, IReader& stream);
    // level != nullptr makes level_vertex_id / game_vertex_id optional: missing ids are approximated on that level.
    // false = reason, the point is unusable.
    bool load_from_config(const CInifile* ini_paths, LPCSTR patrol_name, LPCSTR point_name, const CGameGraph* game_graph, const GameGraph::SLevel* level, string256& reason);
    bool resolve(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross, const CGameGraph* game_graph);
    bool resolve_offmesh(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross, const CGameGraph* game_graph, xr_vector<xr_vector<u32>>& nodes_by_vertex);
    void relocate(const CGameGraph& graph, GameGraph::_GRAPH_ID vertex_id, bool approximate);
    void set_lvid_from_position(const CLevelGraph* level_graph);
    IC const Fvector& position() const;
    IC const u32& level_vertex_id(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross, const CGameGraph* game_graph) const;
    IC const GameGraph::_GRAPH_ID& game_vertex_id(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross, const CGameGraph* game_graph) const;
    IC const u32& flags() const;
    IC const shared_str& name() const;

public:
#ifdef XRGAME_EXPORTS
    const u32& level_vertex_id() const;
    const GameGraph::_GRAPH_ID& game_vertex_id() const;
#endif

#ifdef DEBUG
public:
    IC void path(const CPatrolPath* path);
#endif
};

#include "patrol_point_inline.h"
