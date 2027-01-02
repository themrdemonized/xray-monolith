#include "stdafx.h"
#include "monster_corpse_memory.h"
#include "BaseMonster/base_monster.h"
#include "../../memory_manager.h"
#include "../../visual_memory_manager.h"
#include "../../item_manager.h"
#include "../../ai_object_location.h"

CMonsterCorpseMemory::CMonsterCorpseMemory()
{
    monster = 0;
    time_memory = 10000;
}

CMonsterCorpseMemory::~CMonsterCorpseMemory()
{
}

void CMonsterCorpseMemory::init_external(CBaseMonster* M, TTime mem_time)
{
    monster = M;
    time_memory = mem_time;
}

// A locked corpse is being eaten: other monsters forget it. The monster that locked it (a dog locks
// its EatedCorpse) keeps it, or CBaseMonster::UpdateCL drops its EatedCorpse right after the lock.
static bool is_locked_by_other(const CBaseMonster* monster, const CEntityAlive* corpse)
{
    return corpse != monster->EatedCorpse && const_cast<CEntityAlive*>(corpse)->is_locked_corpse();
}

void CMonsterCorpseMemory::update()
{
    for (xr_vector<const CGameObject*>::const_iterator I = monster->memory().item().objects().begin(); I != monster
                                                                                                                ->memory()
                                                                                                                .item()
                                                                                                                .objects()
                                                                                                                .end();
         ++I)
    {
        if (monster->memory().visual().visible_now(*I))
        {
            const CEntityAlive* p_corpse = smart_cast<const CEntityAlive*>(*I);
            if (!p_corpse || p_corpse->g_Alive())
                continue;
            add_corpse(p_corpse);
        }
    }

    // удалить устаревших врагов
    remove_non_actual();
}

void CMonsterCorpseMemory::add_corpse(const CEntityAlive* corpse)
{
    if (!corpse)
        return;
    if (corpse->m_fFood < 1)
        return; // eaten up: remove_non_actual forgets it, don't remember it again
    if (is_locked_by_other(monster, corpse))
        return;
    SMonsterCorpse corpse_info;
    corpse_info.position = corpse->Position();
    corpse_info.vertex = corpse->ai_location().level_vertex_id();
    corpse_info.time = Device.dwTimeGlobal;
    CORPSE_MAP_IT it = m_objects.find(corpse);
    if (it != m_objects.end())
    {
        // обновить данные о враге
        it->second = corpse_info;
    }
    else
    {
        // добавить врага в список объектов
        m_objects.insert(mk_pair(corpse, corpse_info));
    }
}

bool CMonsterCorpseMemory::is_valid_corpse(const CEntityAlive* corpse)
{
    CORPSE_MAP_IT it = m_objects.find(corpse);
    return it != m_objects.end();
}

void CMonsterCorpseMemory::remove_non_actual()
{
    TTime cur_time = Device.dwTimeGlobal;

    // удалить 'старых' врагов и тех, расстояние до которых > 30м и др.
    for (CORPSE_MAP_IT it = m_objects.begin(), nit; it != m_objects.end(); it = nit)
    {
        nit = it;
        ++nit;
        // проверить условия удаления
        if (!it->first ||
            it->first->g_Alive() ||
            it->first->getDestroy() ||
            (it->second.time + time_memory < cur_time) ||
            (it->first->m_fFood < 1))
        {
            m_objects.erase(it);

            // Lain: fixed by adding "continue"
            continue;
        }

        if (is_locked_by_other(monster, it->first))
        {
            m_objects.erase(it);
            continue;
        }
    }
}

const CEntityAlive* CMonsterCorpseMemory::get_corpse()
{
    CORPSE_MAP_IT it = find_best_corpse();
    if (it != m_objects.end())
    {
        if (is_locked_by_other(monster, it->first))
            return (0);

        return it->first;
    }
    return (0);
}

SMonsterCorpse CMonsterCorpseMemory::get_corpse_info()
{
    SMonsterCorpse ret_val;
    ret_val.time = 0;

    CORPSE_MAP_IT it = find_best_corpse();
    if (it != m_objects.end())
        ret_val = it->second;

    return ret_val;
}

CORPSE_MAP_IT CMonsterCorpseMemory::find_best_corpse()
{
    CORPSE_MAP_IT it = m_objects.end();
    float min_dist = flt_max;

    for (CORPSE_MAP_IT I = m_objects.begin(); I != m_objects.end(); I++)
    {
        if (I->second.position.distance_to(monster->Position()) < min_dist)
        {
            min_dist = I->second.position.distance_to(monster->Position());
            it = I;
        }
    }

    return it;
}

void CMonsterCorpseMemory::remove_links(CObject* O)
{
    for (CORPSE_MAP_IT I = m_objects.begin(); I != m_objects.end(); ++I)
    {
        if ((*I).first == O)
        {
            m_objects.erase(I);
            break;
        }
    }
}
