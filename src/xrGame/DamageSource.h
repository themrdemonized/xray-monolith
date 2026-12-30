#pragma once

class IDamageSource
{
public:
    virtual void SetInitiator(xr_object_id id) = 0;
    virtual xr_object_id Initiator() = 0;
    virtual IDamageSource* cast_IDamageSource()
    {
        return this;
    }
};
