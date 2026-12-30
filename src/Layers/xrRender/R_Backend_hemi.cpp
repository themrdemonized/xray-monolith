#include "stdafx.h"
#pragma hdrstop

#include "r_backend.h"

R_hemi::R_hemi(CBackend& cmd_list_in)
    : cmd_list(cmd_list_in)
{
    unmap();
}

void R_hemi::unmap()
{
    c_pos_faces = nullptr;
    c_neg_faces = nullptr;
    c_material = nullptr;
    c_hotness = nullptr; //--DSR-- HeatVision
    c_glowing = nullptr; //--DSR-- SilencerOverheat
}

void R_hemi::set_pos_faces(float posx, float posy, float posz)
{
    if (c_pos_faces)
        cmd_list.set_c(c_pos_faces, posx, posy, posz, 0);
}

void R_hemi::set_neg_faces(float negx, float negy, float negz)
{
    if (c_neg_faces)
        cmd_list.set_c(c_neg_faces, negx, negy, negz, 0);
}

void R_hemi::set_material(float x, float y, float z, float w)
{
    if (c_material)
        cmd_list.set_c(c_material, x, y, z, w);
}

//--DSR-- HeatVision_start
void R_hemi::set_hotness(float x, float y, float z, float w)
{
    if (c_hotness)
        cmd_list.set_c(c_hotness, x, y, z, w);
}
//--DSR-- HeatVision_end

//--DSR-- SilencerOverheat_start
void R_hemi::set_glowing(float x, float y, float z, float w)
{
    if (c_glowing)
        cmd_list.set_c(c_glowing, x, y, z, w);
}
//--DSR-- SilencerOverheat_end
