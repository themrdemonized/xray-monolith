#ifndef dxThunderboltDescRender_included
#define dxThunderboltDescRender_included
#pragma once

#include "..\..\Include\xrRender\ThunderboltDescRender.h"

class IRender_DetailModel;

class dxThunderboltDescRender : public IThunderboltDescRender
{
public:
    dxThunderboltDescRender() : l_model(0)
    {
    }
    virtual void Copy(IThunderboltDescRender& _in);

    virtual void CreateModel(LPCSTR m_name);
    virtual void DestroyModel();
    //private:
public:
    IRender_DetailModel* l_model;
};

#endif //	dxThunderboltDescRender_included
