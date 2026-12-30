#ifndef _IPHYSICS_SCRIPTED_
#define _IPHYSICS_SCRIPTED_

#pragma once
#include "../xrCore/_noncopyable.h"

class iphysics_scripted;

class iphysics_game_scripted
{
public:
    virtual ~iphysics_game_scripted() {
    };
    virtual iphysics_scripted& iphysics_impl() = 0;
    //protected:
    //	virtual						~iphysics_game_scripted ()	=0 {}
};

class iphysics_scripted
{
public:
    virtual void set(iphysics_game_scripted* g) = 0;
    virtual iphysics_game_scripted* get() = 0;
    // Hands the wrapper to the caller instead of deleting it with this object.
    virtual iphysics_game_scripted* release() = 0;

    virtual ~iphysics_scripted() {
    };
};

class iphysics_scripted_class
{
public:
    //virtual	~iphysics_scripted_class		()	= 0;
    virtual iphysics_scripted& get_scripted() = 0;

protected:
#ifdef _EDITOR
    virtual ~iphysics_scripted_class()
    {
    }
#else
    virtual ~iphysics_scripted_class() = 0
    {
    }
#endif
};

template <class T>
class cphysics_game_scripted : public iphysics_game_scripted,
                               private xray::noncopyable
{
    T* impl;

public:
    cphysics_game_scripted(T* im) : impl(im)
    {
    }

    virtual ~cphysics_game_scripted() {
    };
    virtual iphysics_scripted& iphysics_impl()
    {
        return impl->get_scripted();
    }
    // A Lua handle survives its object's rebuild: the wrapper moves to the replacement.
    void rebind(T* im)
    {
        impl = im;
    }

protected:
    virtual T& physics_impl()
    {
        return *impl;
    }
    virtual const T& physics_impl() const
    {
        return *impl;
    }

public:
    typedef T type_impl;
};

template <class wrap>
wrap* get_script_wrapper(typename wrap::type_impl& E)
{
    wrap* e = smart_cast<wrap*>(E.get_scripted().get());
    if (e)
        return e;

    e = xr_new<wrap>(&E);
    E.get_scripted().set(e);

    VERIFY(smart_cast<wrap*>(E.get_scripted().get()) == e);

    return e;
}
#endif
