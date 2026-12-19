#include "stdafx.h"
#include "../../xrEngine/IGame_Persistent.h"
#include "../../xrEngine/Environment.h"
#include "FVF.h"
#include "../../xrEngine/xr_object.h"
#include "../../xrEngine/PS_instance.h"
#include "LightTrack.h"
#include "xrRender_console.h"
#include "../xrServerEntities/smart_cast.h"

static PortalTraverseDebugStats g_portal_traverse_dbg_stats;
static u32 g_portal_traverse_dbg_last_frame = u32(-1);

namespace
{
u32 command_context_for_graph(CDSGraphManagerPool::GraphContextID context_id, bool alloc_cmd_list)
{
#if defined(USE_DX11)
	if (!alloc_cmd_list || context_id == CDSGraphManagerPool::ContextImmediate)
		return CHW::IMM_CTX_ID;

	VERIFY(context_id >= CDSGraphManagerPool::ContextSunCascade0);
	VERIFY(context_id < CDSGraphManagerPool::ContextCount);
	return u32(context_id) - u32(CDSGraphManagerPool::ContextSunCascade0);
#else
	UNUSED(context_id);
	UNUSED(alloc_cmd_list);
	return 0;
#endif
}
} // namespace

bool PortalTraverseDbg_Enabled()
{
	return !!ps_r__portal_traverse_stats;
}

bool PortalTraverseDbg_IsOptions(u32 options)
{
	return !!(options & (CDSGraphManager::VQ_HOM | CDSGraphManager::VQ_SSA | CDSGraphManager::VQ_FADE));
}

PortalTraverseDebugStats& PortalTraverseDbg_Get()
{
	const u32 frame = Device.dwFrame;
	if (g_portal_traverse_dbg_last_frame != frame)
	{
		g_portal_traverse_dbg_last_frame = frame;
		g_portal_traverse_dbg_stats.reset(frame);
	}

	return g_portal_traverse_dbg_stats;
}

const PortalTraverseDebugStats& PortalTraverseDbg_Peek()
{
	return g_portal_traverse_dbg_stats;
}

void CDSGraphManager::configure(u32 options, u32 doptions, const bool* mask, u32 phase)
{
	i_options = options;
	i_doptions = doptions;
	i_phase = phase;
	std::fill(i_mask, i_mask + fl_max, false);
	std::copy(mask, mask + ConfigMaskCount, i_mask);
}

CDSGraphManagerPool::CDSGraphManagerPool(
	u32 options, u32 doptions, bool(&& mask)[CDSGraphManager::ConfigMaskCount], u32 phase)
{
	m_contexts[ContextImmediate].configure(options, doptions, mask, phase);
	m_allocated[ContextImmediate] = true;
}

CDSGraphManagerPool::~CDSGraphManagerPool()
{
	VERIFY(!m_initialized);
	verify_worker_contexts_released();
}

void CDSGraphManagerPool::initialize()
{
	VERIFY(!m_initialized);
	verify_worker_contexts_released();

	for (u32 context_id = 0; context_id < ContextCount; ++context_id)
		m_contexts[context_id].initialize();

	m_initialized = true;
}

void CDSGraphManagerPool::destroy()
{
	VERIFY(m_initialized);
	reset_all();

	for (u32 context_id = 0; context_id < ContextCount; ++context_id)
		m_contexts[context_id].destroy();

	m_initialized = false;
}

CDSGraphManagerPool::GraphContextID CDSGraphManagerPool::allocate_context(
	u32 options, u32 doptions, bool(&& mask)[CDSGraphManager::ConfigMaskCount], u32 phase, bool alloc_cmd_list)
{
	VERIFY(m_initialized);

	for (u32 context_id = ContextSunCascade0; context_id < ContextCount; ++context_id)
	{
		if (!m_allocated[context_id])
		{
			const auto lease_id = static_cast<GraphContextID>(context_id);
			allocate_context(lease_id, options, doptions, std::move(mask), phase, alloc_cmd_list);
			return lease_id;
		}
	}

	return ContextInvalid;
}

CDSGraphManager& CDSGraphManagerPool::allocate_context(
	GraphContextID context_id, u32 options, u32 doptions,
	bool(&& mask)[CDSGraphManager::ConfigMaskCount], u32 phase, bool alloc_cmd_list)
{
	verify_context_id(context_id);
	VERIFY(m_initialized);
	VERIFY(context_id != ContextImmediate);
	VERIFY(!m_allocated[context_id]);

	CDSGraphManager& context = m_contexts[context_id];
	context.clear();
	context.set_command_context(command_context_for_graph(context_id, alloc_cmd_list));
	context.configure(options, doptions, mask, phase);
	m_allocated[context_id] = true;
	return context;
}

CDSGraphManager& CDSGraphManagerPool::get_context(GraphContextID context_id)
{
	verify_context_id(context_id);
	VERIFY(context_id == ContextImmediate || m_initialized);
	VERIFY(m_allocated[context_id]);
	return m_contexts[context_id];
}

void CDSGraphManagerPool::reset_context(GraphContextID context_id)
{
	verify_context_id(context_id);
	VERIFY(m_initialized);
	VERIFY(m_allocated[context_id]);

	m_contexts[context_id].clear();
}

void CDSGraphManagerPool::release_context(GraphContextID context_id)
{
	verify_context_id(context_id);
	VERIFY(m_initialized);
	VERIFY(context_id != ContextImmediate);
	VERIFY(m_allocated[context_id]);

	CDSGraphManager& context = m_contexts[context_id];
#if defined(USE_DX11)
	if (context.cmd_list.context_id != CHW::IMM_CTX_ID)
	{
		// A submitted command list invalidates its backend before release.
		// A still-deferred backend therefore owns an abandoned recording that
		// must be finished without execution before this context can be reused.
		context.cmd_list.discard();
		context.clear();
	}
#endif

	const bool empty_mask[CDSGraphManager::ConfigMaskCount]{};
	context.configure(0, 0, empty_mask, IRender_interface::PHASE_NORMAL);
	m_allocated[context_id] = false;
}

void CDSGraphManagerPool::reset_all()
{
	for (u32 context_id = ContextSunCascade0; context_id < ContextCount; ++context_id)
	{
		if (m_allocated[context_id])
			release_context(static_cast<GraphContextID>(context_id));
	}

	reset_context(ContextImmediate);
}

template <typename Func>
void CDSGraphManagerPool::for_each_backend(bool include_immediate, Func&& func)
{
	const u32 first_context = include_immediate ? ContextImmediate : ContextSunCascade0;
	for (u32 context_id = first_context; context_id < ContextCount; ++context_id)
		func(m_contexts[context_id].cmd_list);
}

void CDSGraphManagerPool::on_device_create(bool include_immediate)
{
	VERIFY(m_initialized);
	const u32 first_context = include_immediate ? ContextImmediate : ContextSunCascade0;
	for (u32 context_id = first_context; context_id < ContextCount; ++context_id)
	{
#if defined(USE_DX11)
		m_contexts[context_id].set_command_context(
			command_context_for_graph(static_cast<GraphContextID>(context_id), true));
#endif
		m_contexts[context_id].cmd_list.OnDeviceCreate();
	}
}

void CDSGraphManagerPool::on_device_destroy()
{
	VERIFY(m_initialized);
	for_each_backend(true, [](CBackend& cmd_list)
	{
		cmd_list.OnDeviceDestroy();
	});
}

void CDSGraphManagerPool::setup_states(bool include_immediate)
{
	VERIFY(m_initialized);
	for_each_backend(include_immediate, [](CBackend& cmd_list)
	{
		cmd_list.SetupStates();
	});
}

void CDSGraphManagerPool::on_frame_begin()
{
	VERIFY(m_initialized);
	for_each_backend(true, [](CBackend& cmd_list)
	{
		cmd_list.OnFrameBegin();
		cmd_list.set_CullMode(CULL_CW);
		cmd_list.set_CullMode(CULL_CCW);
	});
}

void CDSGraphManagerPool::on_frame_end()
{
	VERIFY(m_initialized);
	for_each_backend(true, [](CBackend& cmd_list)
	{
		cmd_list.OnFrameEnd();
	});
}

void CDSGraphManagerPool::set_cache_xform(Fmatrix& mView, Fmatrix& mProject)
{
	VERIFY(m_initialized);
	for_each_backend(true, [&mView, &mProject](CBackend& cmd_list)
	{
		cmd_list.set_xform_view(mView);
		cmd_list.set_xform_project(mProject);
	});
}

void CDSGraphManagerPool::set_cache_xform_prev(Fmatrix& mView, Fmatrix& mProject)
{
	VERIFY(m_initialized);
	for_each_backend(true, [&mView, &mProject](CBackend& cmd_list)
	{
		cmd_list.set_xform_view_prev(mView);
		cmd_list.set_xform_project_prev(mProject);
	});
}

void CDSGraphManagerPool::verify_context_id(GraphContextID context_id) const
{
	VERIFY(context_id < ContextCount);
}

void CDSGraphManagerPool::verify_worker_contexts_released() const
{
	VERIFY(m_allocated[ContextImmediate]);

	for (u32 context_id = ContextSunCascade0; context_id < ContextCount; ++context_id)
		VERIFY(!m_allocated[context_id]);
}

void CDSGraphManager::traverse(CSector* start, CFrustum& F, Fvector& vBase, Fmatrix& mXFORM)
{
	if (!start) return;
	PROF_EVENT("CDSGraphManager::traverse", PROF_CAT(Visibility))

	if (i_options & VQ_FADE)
	{
		xrCriticalSectionGuard guard(&P_CS);
		f_portals.clear();
	}

	i_vBase				= vBase;
	i_frustum			= F;
	i_mXFORM			= mXFORM;
	i_start				= start;

    RGraph.mapLOD.clear();

	xrSRWLockGuard guard(&S_LC,false);
	if(m_sector_frustums.size())
	{
		for (auto& pair : m_sector_frustums)
		{
			pair.val.first.clear();
			pair.val.second.clear();
		}
	}
	// Keep sector-frustum map frame-local: stale sector keys from previous
	// frames create empty-frustum entries and skew static capture decisions.
	m_sector_frustums.clear();
	m_static_seen.clear();
	i_start->traverse(std::move(F),*this);
}

u32 CDSGraphManager::bus_live_bits = 0;
u32 CDSGraphManager::bus_layer_bits = 0;
u32 CDSGraphManager::bus_hidden_bits = 0;
u32 CDSGraphManager::bus_forward_bits = 0;

void CDSGraphManager::set_Object(IRenderable* O)
{
	val_pObject = O;		// nullptr is OK, trust me :)
	val_busTag = O ? O->renderable.bus_mask & bus_live_bits : 0;
#if RENDER==R_R1
	if (val_pObject)
	{
		VERIFY(smart_cast<CObject*>(O) || smart_cast<CPS_Instance*>(O));
		if (O->renderable.pROS) { VERIFY(smart_cast<CROS_impl*>(O->renderable.pROS)); }
	}
	if (CRender::PHASE_NORMAL == i_phase)
	{
		if (RImplementation.L_Shadows)
			RImplementation.L_Shadows->set_object(O, *this);

		if (RImplementation.L_Projector)
			RImplementation.L_Projector->set_object(O, *this);
	}
	else
	{
		if (RImplementation.L_Shadows)
			RImplementation.L_Shadows->set_object(0, *this);

		if (RImplementation.L_Projector)
			RImplementation.L_Projector->set_object(0, *this);
	}
#endif // RENDER==R_R1
}

void CDSGraphManager::fade_portal	(CPortal* _p, float ssa)
{
	if(RImplementation.HOM.visible(_p->S))
	{
		xrCriticalSectionGuard guard(&P_CS);
		f_portals.insert(_p, ssa);
	}
}
void CDSGraphManager::initialize	()
{
	reset_command_context();
	f_shader.create					("portal");
	f_geom.create					(FVF::F_L, dxRenderDeviceRender::Instance().Vertex.Buffer(), 0);
}
void CDSGraphManager::destroy		()
{
	f_geom.destroy					();
	f_shader.destroy				();
	reset_command_context();
}

void CDSGraphManager::set_command_context(u32 context_id)
{
#if defined(USE_DX11)
	VERIFY(context_id < CHW::D3DContextCount);
	cmd_list.context_id = context_id;
#elif defined(USE_DX10)
	static_assert(CHW::D3DContextCount == 1);
	static_assert(CHW::IMM_CTX_ID == 0);
	VERIFY(context_id == CHW::IMM_CTX_ID);
	cmd_list.context_id = CHW::IMM_CTX_ID;
#endif
}

void CDSGraphManager::reset_command_context()
{
#if defined(USE_DX10) || defined(USE_DX11)
	set_command_context(CHW::IMM_CTX_ID);
#endif
}

extern float r_ssaDISCARD			;
extern float r_ssaLOD_A, r_ssaLOD_B ;
void CDSGraphManager::fade_render	()
{
	xrCriticalSectionGuard guard(&P_CS);
	if (!f_portals.size()) return;

	// re-sort, back to front
	if(!psDeviceFlags.test(rsDrawPortals))
	{
		std::sort(f_portals.begin(), f_portals.end(),
		[&](const auto& _1, const auto& _2)
		{
			float		d1 = i_vBase.distance_to_sqr(_1.key->S.P);
			float		d2 = i_vBase.distance_to_sqr(_2.key->S.P);
			return		d2 > d1;	// descending, back to front
		});
	}
	
	// calc poly-count
	u32		_pcount					= 0;
	for		(auto& fp : f_portals)	_pcount	+= fp.key->getPoly().size()-2;

	// fill buffers
	u32			_offset				= 0;
	FVF::L*		_v					= (FVF::L*)dxRenderDeviceRender::Instance().Vertex.Lock(_pcount*3,f_geom.stride(),_offset);
	float		ssaRange			= r_ssaLOD_A - r_ssaLOD_B;
	Fvector		_ambient_f			= g_pGamePersistent->Environment().CurrentEnv->ambient;
	u32			_ambient			= psDeviceFlags.test(rsDrawPortals) ? u32(-1) : color_rgba_f(_ambient_f.x,_ambient_f.y,_ambient_f.z,0.f);
	for (auto& fp : f_portals)
	{
		CPortal*					_P		= fp.key;
		u32							_clr=u32(-1);
		if(psDeviceFlags.test(rsDrawPortals))
			_clr	= color_rgba(0,255,100,255);
		else
		{
			float						_ssa	= fp.val;
			float		ssaDiff					= _ssa-r_ssaLOD_B	;
			float		ssaScale				= ssaDiff/ssaRange	;
			int			iA						= iFloor((1-ssaScale)*255.5f);	clamp(iA,0,255);
			_clr	= subst_alpha(_ambient,u32(iA));	
		}

		// fill polys
		u32			_polys					= _P->getPoly().size()-2;
		for			(u32 _pit=0; _pit<_polys; _pit++)	{
			_v->set	(_P->getPoly()[0],		_clr);	_v++;
			_v->set (_P->getPoly()[_pit+1],_clr);	_v++;
			_v->set (_P->getPoly()[_pit+2],_clr);	_v++;
		}
	}
	dxRenderDeviceRender::Instance().Vertex.Unlock			(_pcount*3,f_geom.stride());

	// render
	RCache.set_xform_world			(Fidentity);
	RCache.set_Shader				(f_shader);
	RCache.set_Geometry				(f_geom);
	RCache.set_CullMode				(CULL_NONE);
	RCache.Render					(D3DPT_TRIANGLELIST,_offset,_pcount);
	RCache.set_CullMode				(CULL_CCW);

	// cleanup
	f_portals.clear					();
}
