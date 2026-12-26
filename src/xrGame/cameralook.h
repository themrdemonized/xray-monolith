#pragma once

#include "../xrEngine/CameraBase.h"

// Camera ray that skips the local driver, their vehicle and passable geometry.
collide::rq_result GetPickResult(Fvector pos, Fvector dir, float range, CObject* ignore);

class CCameraLook : public CCameraBase
{
	typedef CCameraBase inherited;

protected:
	Fvector2 lim_zoom;
	float dist, prev_d;
public:
	CCameraLook(CObject* p, u32 flags = 0);
	virtual ~CCameraLook();
	virtual void Load(LPCSTR section);
	virtual void Move(int cmd, float val = 0, float factor = 1.0f);

	virtual void OnActivate(CCameraBase* old_cam);
	virtual void Update(Fvector& point, Fvector& noise_dangle);

	virtual float GetWorldYaw() { return -yaw; };
	virtual float GetWorldPitch() { return pitch; };
protected:
	void UpdateDistance(Fvector& point);
};

// Chase/free camera of drivable cars. Its collision ray ignores the car, the driver and passable
// materials (bushes), and never pulls the camera in front of its pivot.
class CCameraCarLook : public CCameraLook
{
	typedef CCameraLook inherited;
public:
	CCameraCarLook(CObject* p, u32 flags = 0) : CCameraLook(p, flags), m_overhaul(false)
	{
	}

	virtual void Update(Fvector& point, Fvector& noise_dangle);
	bool m_overhaul; // set by the car: false keeps the stock camera (Vehicle Handling Overhaul not active)
};

class CCameraLook2 : public CCameraLook
{
public:
	static Fvector m_cam_offset;
protected:
	CObject* m_locked_enemy;
	Fvector2 m_autoaim_inertion_yaw;
	Fvector2 m_autoaim_inertion_pitch;
	void UpdateAutoAim();
public:
	CCameraLook2(CObject* p, u32 flags = 0): CCameraLook(p, flags) { m_locked_enemy = NULL; };

	virtual ~CCameraLook2()
	{
	}

	virtual void OnActivate(CCameraBase* old_cam);
	virtual void Update(Fvector& point, Fvector& noise_dangle);
	virtual void Load(LPCSTR section);
};

class CCameraFixedLook : public CCameraLook
{
	typedef CCameraLook inherited;
public:
	CCameraFixedLook(CObject* p, u32 flags = 0) : CCameraLook(p, flags)
	{
	};

	virtual ~CCameraFixedLook()
	{
	};
	virtual void Load(LPCSTR section);
	virtual void Move(int cmd, float val = 0, float factor = 1.0f);
	virtual void OnActivate(CCameraBase* old_cam);
	virtual void Update(Fvector& point, Fvector& noise_dangle);
	virtual void Set(float Y, float P, float R);
private:
	Fquaternion m_final_dir;
	Fquaternion m_current_dir;
};
