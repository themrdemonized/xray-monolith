////////////////////////////////////////////////////////////////////////////
//	Module 		: patrol_path.h
//	Created 	: 15.06.2004
//  Modified 	: 15.06.2004
//	Author		: Dmitriy Iassenev
//	Description : Patrol path
////////////////////////////////////////////////////////////////////////////

#pragma once

#include "stdafx.h"
#include "graph_abstract.h"
#include "patrol_point.h"

class CPatrolPath : public CGraphAbstractSerialize<CPatrolPoint, float, u32>
{
private:
    struct CAlwaysTrueEvaluator
    {
        IC bool operator()(const Fvector& position) const
        {
            return (true);
        }
    };

protected:
    typedef CGraphAbstractSerialize<CPatrolPoint, float, u32> inherited;

public:
#ifdef DEBUG
    shared_str m_name;
#endif

public:
    CPatrolPath(shared_str name = "");
    virtual ~CPatrolPath();
    CPatrolPath& load_raw(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross, const CGameGraph* game_graph, IReader& stream);
    // level != nullptr: points may omit their vertex ids
    bool load_from_config(const CInifile* ini_paths, LPCSTR patrol_name, const CGameGraph* game_graph, const GameGraph::SLevel* level, string256& reason);
    bool load_fragment(const CGameGraph& graph, GameGraph::_LEVEL_ID level_id, IReader& stream, string256& reason);
    u32 resolve(const CLevelGraph* level_graph, const CGameLevelCrossTable* cross, const CGameGraph* game_graph, xr_vector<xr_vector<u32>>& nodes_by_vertex);
    u32 approximate_level(const CGameGraph& graph, GameGraph::_LEVEL_ID level_id);
    // Level of the first point on the AI map (level vertex id != -1): points off it carry no valid game vertex.
    bool on_level(const CGameGraph& graph, GameGraph::_LEVEL_ID level_id) const;
    IC const CVertex* point(shared_str name) const;
    template <typename T>
    IC const CVertex* point(const Fvector& position, const T& evaluator) const;
    IC const CVertex* point(const Fvector& position) const;

private:
    // "<point>(<probability>)" -> (vertex id, probability). false = reason.
    static bool parse_point_link(const xr_string& link, const xr_map<shared_str, u32>& vertex_ids_by_name, std::pair<u16, float>& result, string256& reason);

#ifdef DEBUG
public:
    virtual void load(IReader& stream);
    IC void name(const shared_str& name);
#endif
};

#include "patrol_path_inline.h"
