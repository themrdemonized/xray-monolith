#include "stdafx.h"

#include "physics_scripted.h"

cphysics_scripted::~cphysics_scripted()
{
    xr_delete(m_game_scripted);
}

void cphysics_scripted::set(iphysics_game_scripted* g)
{
    R_ASSERT(g);
    R_ASSERT(!m_game_scripted);
    R_ASSERT(&(g->iphysics_impl()) == this);
    m_game_scripted = g;
}

iphysics_game_scripted* cphysics_scripted::release()
{
    iphysics_game_scripted* g = m_game_scripted;
    m_game_scripted = nullptr;
    return g;
}
