#ifndef dxPixEventWrapper_included
#define dxPixEventWrapper_included
#pragma once

#ifdef DEBUG

#define PIX_EVENT(Name) dxPixEventWrapper pixEvent##Name(RCache, L#Name)
#define PIX_EVENT_CTX(C, Name) dxPixEventWrapper pixEvent##Name(C, L#Name)

class CBackend;

class dxPixEventWrapper
{
public:
    dxPixEventWrapper(CBackend& cmd_list, LPCWSTR wszName);
    ~dxPixEventWrapper();

private:
    CBackend& cmd_list;
};
#else //	DEBUG

#define PIX_EVENT(Name) \
    {                   \
        ;               \
    }
#define PIX_EVENT_CTX(C, Name) \
    {                          \
        ;                      \
    }

#endif //	DEBUG

#endif //	dxPixEventWrapper_included
