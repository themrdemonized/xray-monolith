// DetailManager.h: interface for the CDetailManager class.
//
//////////////////////////////////////////////////////////////////////
#pragma once

#include "../../xrCore/xrpool.h"
#include "detailformat.h"
#include "detailmodel.h"
#if defined(USE_VK)
//	`light` is only ever passed through here (hw_Render takes one so the shadow
//	pass can reject by range) and never dereferenced. Including light.h would
//	drag in the dsgraph manager and the light package, neither of which R5
//	builds, so the declaration is all that is wanted.
class light;

#else
#include "light.h"
#endif

#ifdef _EDITOR
//.	#include	"ESceneClassList.h"
	const int	dm_max_decompress	= 14;
	class CCustomObject;
	typedef u32	ObjClassID;

    typedef xr_list<CCustomObject*> 		ObjectList;
    typedef ObjectList::iterator 			ObjectIt;
    typedef xr_map<ObjClassID,ObjectList> 	ObjectMap;
    typedef ObjectMap::iterator 			ObjectPairIt;

#else
const int dm_max_decompress = 7;
#endif
//const int		dm_size				= 24;								//!
const int dm_cache1_count = 4; // 
//const int 		dm_cache1_line		= dm_size*2/dm_cache1_count;		//! dm_size*2 must be div dm_cache1_count
const int dm_max_objects = 16383; // v4 14-bit id range (0x3FFF reserved for empty)
const int dm_obj_in_slot = 4;
//const int		dm_cache_line		= dm_size+1+dm_size;
//const int		dm_cache_size		= dm_cache_line*dm_cache_line;
//const float		dm_fade				= float(2*dm_size)-.5f;
const float dm_slot_size = DETAIL_SLOT_SIZE;


//AVO: detail radius
#include "../../build_config_defines.h"
#ifdef DETAIL_RADIUS
const u32 dm_max_cache_size = 62001 * 2; // assuming max dm_size = 124
extern u32 dm_size;
extern u32 dm_cache1_line;
extern u32 dm_cache_line;
extern u32 dm_cache_size;
extern float dm_fade;
extern u32 dm_current_size; //				= iFloor((float)ps_r__detail_radius/4)*2;				//!
extern u32 dm_current_cache1_line;
//		= dm_current_size*2/dm_cache1_count;		//! dm_current_size*2 must be div dm_cache1_count
extern u32 dm_current_cache_line; //		= dm_current_size+1+dm_current_size;
extern u32 dm_current_cache_size; //		= dm_current_cache_line*dm_current_cache_line;
extern float dm_current_fade; //				= float(2*dm_current_size)-.5f;
extern float ps_current_detail_density;
extern float ps_current_detail_height;
#else
const int		dm_size = 24;								//!
const int 		dm_cache1_line = dm_size * 2 / dm_cache1_count;		//! dm_size*2 must be div dm_cache1_count
const int		dm_cache_line = dm_size + 1 + dm_size;
const int		dm_cache_size = dm_cache_line * dm_cache_line;
const float		dm_fade = float(2 * dm_size) - .5f;
#endif


class ECORE_API CDetailManager
{
public:

	float fade_distance = 99999;
	Fvector light_position;
#if defined(USE_VK)
	//	Range of the casting light. R5 has no light object to dereference, so
	//	the shadow pass caller sets this next to light_position and the draw
	//	rejects instances outside it.
	float light_range = 99999;
	//	Whether the casting light's own sector traversal reached pOutdoorSector.
	//	Set by the shadow pass caller; true for every pass that does not set it.
	bool light_sector_visible = true;
#endif

	void details_clear();

	struct SlotItem
	{
		// один кустик
		Fvector hpb;
		float scale_calculated;
		Fvector pos;
		float c_hemi;
		float c_sun;
		float distance;
		Fvector position;
		Fvector normal;
		float alpha;
		float alpha_target;
#if RENDER==R_R1
		Fvector c_rgb;
#endif

		float scale;
		u8 vis_ID; // индекс в visibility списке он же тип [не качается, качается1, качается2]
#if defined(USE_VK)
		//	Set when this object is the base of a SlotItemTrig. Lives in the padding after vis_ID, so it costs no bytes.
		u8 has_hpb_trig;
#endif
	};

#if defined(USE_VK)
	//	A SlotItem that also carries the six sines and cosines Fmatrix::setHPB(hpb) starts from, in its order: sin h,
	//	cos h, sin p, cos p, sin b, cos b. Written once at decompression; hpb never changes afterwards, so the four-row
	//	`array` fill rebuilds the rotation from these with setHPB's own products instead of calling sinf/cosf for every
	//	blade of every pass. Only manufactured when the four-row layout is in use (hw_array_rows), because nothing else
	//	reads them; every other item is a plain SlotItem.
	struct SlotItemTrig : SlotItem
	{
		float hpb_trig[6];
	};
	static_assert(sizeof(SlotItem) == 80, "the trig cache must not widen the base item");
	static_assert(sizeof(SlotItemTrig) == sizeof(SlotItem) + sizeof(float[6]), "SlotItemTrig adds only the six floats");
#endif

	DEFINE_VECTOR(SlotItem*, SlotItemVec, SlotItemVecIt);

	class VisibleSlotList
	{
		xr_vector<const SlotItemVec*> m_slots;
		u32 m_total_items = 0;

	public:
		// Slot lists must be finalized before insertion and remain unchanged until clear.
		void add(const SlotItemVec& items)
		{
			if (items.empty())
				return;
			m_slots.push_back(&items);
			m_total_items += items.size();
		}

		void clear_not_free()
		{
			m_slots.clear_not_free();
			m_total_items = 0;
		}

		bool empty() const { return m_slots.empty(); }
		u32 total_items() const { return m_total_items; }
		auto begin() const { return m_slots.begin(); }
		auto end() const { return m_slots.end(); }
	};

	struct SlotPart
	{
		// 
		u32 id; // ID модельки
		SlotItemVec items; // список кустиков
		SlotItemVec r_items[3]; // список кустиков for render
	};

	enum SlotType
	{
		stReady = 0,
		// Ready to use
		stPending,
		// Pending for decompression

		stFORCEDWORD = 0xffffffff
	};

	struct Slot
	{
		// распакованый слот размером DETAIL_SLOT_SIZE
		struct
		{
			u32 empty :1;
			u32 type :1;
			u32 frame :30;
		};

		int sx, sz; // координаты слота X x Y
		vis_data vis; // 
		SlotPart G[dm_obj_in_slot]; // 
		bool hidden;

		Slot()
		{
			frame = 0;
			empty = 1;
			type = stReady;
			sx = sz = 0;
			vis.clear();
		}
	};

	struct CacheSlot1
	{
		u32 empty;
		vis_data vis;
		Slot** slots[dm_cache1_count * dm_cache1_count];

		CacheSlot1()
		{
			empty = 1;
			vis.clear();
		}
	};

	typedef xr_vector<VisibleSlotList> vis_list;
	typedef xr_vector<CDetail*> DetailVec; // dynamic; 14-bit id range enforced at Load()
	typedef DetailVec::iterator DetailIt;
	typedef poolSS<SlotItem, 4096> PSS;
#if defined(USE_VK)
	typedef poolSS<SlotItemTrig, 4096> PSST;
#endif
public:
	int dither [16][16];
public:
	// swing values
	struct SSwingValue
	{
		float rot1;
		float rot2;
		float amp1;
		float amp2;
		float speed;
		void lerp(const SSwingValue& v1, const SSwingValue& v2, float factor);
	};

	SSwingValue swing_desc[2];
	SSwingValue swing_current;
	float m_time_rot_1;
	float m_time_rot_2;
	float m_time_pos;
	float m_global_time_old;
public:
	IReader* dtFS;
	DetailHeader dtH;
	DetailSlot* dtSlots; // note: pointer into VFS
	DetailSlot DS_empty;

public:
	DetailVec objects;
	vis_list m_visibles [3]; // 0=still, 1=Wave1, 2=Wave2

#ifndef _EDITOR
	xrXRC xrc;
#endif
	//AVO: detail draw raius
	//CacheSlot1 					cache_level1[dm_cache1_line][dm_cache1_line];
	//Slot*							cache		[dm_cache_line][dm_cache_line];	// grid-cache itself
	//svector<Slot*,dm_cache_size>	cache_task;									// non-unpacked slots
	//Slot							cache_pool	[dm_cache_size];				// just memory for slots

#ifdef DETAIL_RADIUS
	CacheSlot1** cache_level1;
	Slot*** cache; // grid-cache itself
	svector<Slot*, dm_max_cache_size> cache_task; // non-unpacked slots
	Slot* cache_pool; // just memory for slots
#else
    CacheSlot1 						cache_level1[dm_cache1_line][dm_cache1_line];
    Slot*							cache[dm_cache_line][dm_cache_line];	// grid-cache itself
    svector<Slot*, dm_cache_size>	cache_task;									// non-unpacked slots
    Slot							cache_pool[dm_cache_size];				// just memory for slots*/
#endif

	int cache_cx;
	int cache_cz;

	PSS poolSI; // pool из которого выделяются SlotItem
#if defined(USE_VK)
	//	Items are SlotItemTrig from poolSIT when hw_array_rows is 4, SlotItem from poolSI otherwise. The layout is fixed by
	//	hw_Load_Shaders, which Load runs after cache_Initialize has emptied every slot and before any slot is decompressed,
	//	so no item outlives a layout change; has_hpb_trig routes the release to the pool that made the item regardless.
	PSST poolSIT;

	SlotItem* slot_item_create()
	{
		if (hw_array_rows != 4)
			return poolSI.create();
		SlotItemTrig* P = poolSIT.create();
		P->has_hpb_trig = 1;
		return P;
	}

	void slot_item_destroy(SlotItem*& P)
	{
		if (P->has_hpb_trig)
		{
			SlotItemTrig* T = static_cast<SlotItemTrig*>(P);
			poolSIT.destroy(T);
			P = nullptr;
		}
		else
			poolSI.destroy(P);
	}
#endif

	void UpdateVisibleM();
	void UpdateVisibleS();
public:
#ifdef _EDITOR
	virtual ObjectList* 			GetSnapList		()=0;
#endif


	// Hardware processor
	u32 hw_BatchSize;
#if defined(USE_VK)
	//	A detail shader takes its blades one of two ways. Under USE_DX11 the r3 shaders read a `detail_buffer` structured
	//	buffer by instance and draw CDetail's own mesh. Otherwise they read 61 blades from an `array` constant, indexed by a
	//	value baked into the batched vertex buffer below. Installed game data and mods can carry either kind.
	static constexpr u32 hw_array_blades = 61;
	//	float4 rows one blade takes in `array`, read from its declared size. Shaders from before upstream's grass rewrite
	//	declare `float4 array[61 * 4]`: three matrix rows and a colour. Later ones declare `float2x4 array[61]`:
	//	{hpb, scale} and {pos, hemi}.
	static u32 hw_array_rows_of(const R_constant& array)
	{
		return array.vs.size >= hw_array_blades * 4 * sizeof(Fvector4) ? 4u : 2u;
	}
	//	Whether any detail object's shader reads `array`, and the layout the batched buffer's blade index is built for.
	//	Set by hw_Load_Shaders; the batched buffer exists only when hw_batched.
	bool hw_batched = false;
	u32 hw_array_rows = 2;
#endif
#if !defined(USE_DX11)	
	ref_geom hw_Geom;	
	ID3DVertexBuffer* hw_VB;
	ID3DIndexBuffer* hw_IB;
#endif
	ref_constant hwc_consts;
	ref_constant hwc_wave;
	ref_constant hwc_wind;
	ref_constant hwc_array;
	ref_constant hwc_s_consts;
	ref_constant hwc_s_xform;
	ref_constant hwc_s_array;
	void hw_Load();
	void hw_Load_Geom();
	void hw_Load_Shaders();
	void hw_Unload();
	void hw_Render(light* L = nullptr);

#if defined(USE_DX11)
	xr_map<u32, ID3D11ShaderResourceView*> detailSRV_map;
	xr_map<u32, ID3D11Buffer*> detailBuffer_map;
#endif

#if defined(USE_DX10) || defined(USE_DX11) || defined(USE_VK)
	void hw_Render_dump(const Fvector4 &consts, const Fvector4 &wave, const Fvector4 &wind, const Fvector4& prev_wave, const Fvector4& prev_wind, u32 var_id, u32 lod_id, light* L = nullptr);
#else	//	USE_DX10
	void hw_Render_dump(ref_constant array, u32 var_id, u32 lod_id, u32 c_base, light* L = nullptr);
#endif	//	USE_DX10

public:
	// get unpacked slot
	DetailSlot& QueryDB(int sx, int sz);

	void cache_Initialize();
	void cache_Update(int sx, int sz, Fvector& view, int limit);
	void cache_Task(int gx, int gz, Slot* D);
	Slot* cache_Query(int sx, int sz);
	void cache_Decompress(Slot* D);
	BOOL cache_Validate();
	// cache grid to world
	int cg2w_X(int x) { return cache_cx - dm_size + x; }
	int cg2w_Z(int z) { return cache_cz - dm_size + (dm_cache_line - 1 - z); }
	// world to cache grid 
	int w2cg_X(int x) { return x - cache_cx + dm_size; }
	int w2cg_Z(int z) { return cache_cz - dm_size + (dm_cache_line - 1 - z); }

	void Load();
	void Unload();
	void Render();

	/// MT stuff
	u32 m_frame_calc;
	xr_atomic_u32 m_frame_rendered;
	xrCriticalSection m_mt_calc_guard;
	void __stdcall MT_CALC();

	CDetailManager();
	virtual ~CDetailManager();
};

extern bool details_reload_pending;
void details_reload(CDetailManager*& D);

