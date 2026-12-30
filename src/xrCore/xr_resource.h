#pragma once
#include "_thread_types.h"
#include <fast_dynamic_cast/fast_dynamic_cast.hpp>

// resource itself, the base class for all derived resources
class XRCORE_API xr_resource
{
public:
    xr_resource() = default;
    virtual ~xr_resource() = default;

    xr_resource(const xr_resource&) : ref_count(0)
    {
    }
    xr_resource& operator=(const xr_resource&)
    {
        return *this;
    }

    xr_atomic_u32 ref_count{0};

    // count the final release leaves behind while the resource is being deleted
    static constexpr u32 DYING = 1u << 31;

    // takes a reference unless the final release already marked the resource dying
    bool try_acquire()
    {
        u32 c = ref_count.load(std::memory_order_relaxed);
        while (!(c & DYING))
            if (ref_count.compare_exchange_weak(c, c + 1, std::memory_order_relaxed))
                return true;
        return false;
    }
};

class XRCORE_API xr_resource_flagged : public xr_resource
{
public:
    enum
    {
        RF_REGISTERED = 1 << 0
    };

    u32 dwFlags{0};
    int skinning{0};
    bool hud_disabled{false};
};

class XRCORE_API xr_resource_named : public xr_resource_flagged
{
public:
    shared_str cName{0};

    const char* set_name(const char* name)
    {
        cName = name;
        return *cName;
    }
};

// resptr_BASE
template <class T>
class resptr_base
{
protected:
    T* p_;

protected:
    // ref-counting
    void _inc()
    {
        if (0 == p_)
            return;
        p_->ref_count.fetch_add(1, std::memory_order_relaxed);
    }

    void _dec()
    {
        if (0 == p_)
            return;
        // the final release marks the resource dying so lookups skip it
        u32 c = p_->ref_count.load(std::memory_order_relaxed);
        while (!p_->ref_count.compare_exchange_weak(c, c == 1 ? xr_resource::DYING : c - 1,
                                                    std::memory_order_acq_rel, std::memory_order_relaxed))
        {
        }
        if (c == 1)
            xr_delete(p_);
    }

public:
    ICF void _set(T* rhs)
    {
        if (0 != rhs)
            rhs->ref_count.fetch_add(1, std::memory_order_relaxed);
        _dec();
        p_ = rhs;
    }

    ICF void _set(resptr_base<T> const& rhs)
    {
        T* prhs = rhs._get();
        _set(prhs);
    }

    ICF T* _get() const
    {
        return p_;
    }
    void _clear()
    {
        p_ = 0;
    }
};

// resptr_CORE
template <class T, typename C>
class resptr_core : public C
{
protected:
    typedef resptr_core this_type;
    typedef resptr_core<T, C> self;

public:
    // construction
    resptr_core()
    {
        p_ = 0;
    }

    resptr_core(T* p, bool add_ref = true)
    {
        p_ = p;
        if (add_ref)
            _inc();
    }

    resptr_core(const self& rhs)
    {
        p_ = rhs.p_;
        _inc();
    }

    ~resptr_core()
    {
        _dec();
    }

    // assignment
    self& operator=(const self& rhs)
    {
        _set(rhs);
        return (self&)*this;
    }

    // accessors
    T& operator*() const
    {
        return *p_;
    }
    T* operator->() const
    {
        return p_;
    }

    // unspecified bool type
    typedef T* (resptr_core::*unspecified_bool_type)() const;
    operator unspecified_bool_type() const
    {
        return p_ == 0 ? 0 : &resptr_core::_get;
    }
    bool operator!() const
    {
        return p_ == 0;
    }
    operator bool() const
    {
        return p_ != 0;
    }

    // fast swapping
    void swap(self& rhs)
    {
        T* tmp = p_;
        p_ = rhs.p_;
        rhs.p_ = tmp;
    }
};

// res_ptr == res_ptr
// res_ptr != res_ptr
// const res_ptr == ptr
// const res_ptr != ptr
// ptr == const res_ptr
// ptr != const res_ptr
// res_ptr < res_ptr
// res_ptr > res_ptr
template <class T, class U, typename D>
inline bool operator==(resptr_core<T, D> const& a, resptr_core<U, D> const& b)
{
    return a._get() == b._get();
}

template <class T, class U, typename D>
inline bool operator!=(resptr_core<T, D> const& a, resptr_core<U, D> const& b)
{
    return a._get() != b._get();
}

template <class T, typename D>
inline bool operator==(resptr_core<T, D> const& a, T* b)
{
    return a._get() == b;
}

template <class T, typename D>
inline bool operator!=(resptr_core<T, D> const& a, T* b)
{
    return a._get() != b;
}

template <class T, typename D>
inline bool operator==(T* a, resptr_core<T, D> const& b)
{
    return a == b._get();
}

template <class T, typename D>
inline bool operator!=(T* a, resptr_core<T, D> const& b)
{
    return a != b._get();
}

template <class T, typename D>
inline bool operator<(resptr_core<T, D> const& a, resptr_core<T, D> const& b)
{
    return std::less<T*>()(a._get(), b._get());
}

template <class T, typename D>
inline bool operator>(resptr_core<T, D> const& a, resptr_core<T, D> const& b)
{
    return std::less<T*>()(b._get(), a._get());
}

// externally visible swap
template <class T, typename D>
void swap(resptr_core<T, D>& lhs, resptr_core<T, D>& rhs)
{
    lhs.swap(rhs);
}

// mem_fn support
template <class T, typename D>
T* get_pointer(resptr_core<T, D> const& p)
{
    return p.get();
}

// casting
template <class T, class U, typename D>
resptr_core<T, D> static_pointer_cast(resptr_core<U, D> const& p)
{
    return static_cast<T*>(p.get());
}

template <class T, class U, typename D>
resptr_core<T, D> dynamic_pointer_cast(resptr_core<U, D> const& p)
{
    return fast_dynamic_cast<T*>(p.get());
}
