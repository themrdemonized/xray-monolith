//	r5_console.cpp - r5_console.h: the console variables and commands only the Vulkan renderer has.

#include "stdafx.h"
#include "r5_console.h"
#include "r5_upscaler.h"
#include "r5_latency.h"
#include "../xrRenderVK/vkResidency.h"
#include "../../xrEngine/xr_ioconsole.h"
#include "../../xrEngine/xr_ioc_cmd.h"

//	r5_upscaler.h and r5_latency.h are included for the type check alone: the shared console declares the entry
//	points it calls in xrRender_console.h, and a signature that differs from the R5 header's fails here.

int r__vkdebug_gbuffer = 0;
int r__vk_grade_windowed = 0;
float r__vk_streaming_budget = 0.80f;
int r__vk_prewarm_ms = 1500;
int r__vk_ram_payload_mb = 1536;
int r__vk_spot_atlas_pack = 1;
int r__vk_split_submit = 0;
int r__vk_depth_ro = 0;

namespace
{
//	Integer diagnostic that is never written to user.ltx.
class CCC_IntegerNoSave : public CCC_Integer
{
public:
	CCC_IntegerNoSave(LPCSTR N, int* V, int _min = 0, int _max = 999) :
		CCC_Integer(N, V, _min, _max) { ; }
	virtual void Save(IWriter* F) { ; }
};

//	vk_residency <texture_name> <skip>   - request an exact resident top-mip skip
//	vk_residency status <texture_name>   - report requested/wanted/resident/pending/state
//	vk_residency auto                    - report the automatic controller's status line
//	Only tokenizes and reports the synchronous admission result; demotion and promotion live in
//	vkResidency.h/.cpp.
class CCC_VK_Residency : public IConsole_Command
{
public:
	CCC_VK_Residency(LPCSTR N) : IConsole_Command(N) {};

	virtual void Execute(LPCSTR args)
	{
		string256 tok1, tok2;
		tok1[0] = 0;
		tok2[0] = 0;
		sscanf(args, "%255s %255s", tok1, tok2);

		if (EQ(tok1, "auto"))
		{
			// string4096: the line is built from four string512 parts plus template text, so a
			// shorter buffer truncates it once both texture names are set.

			string4096 out;
			r5_vk_residency_auto_status(out, sizeof(out));
			Msg("- vk_residency auto: %s", out);
			return;
		}

		if (0 == tok1[0] || 0 == tok2[0])
		{
			InvalidSyntax();
			return;
		}

		if (EQ(tok1, "status"))
		{
			string256 out;
			if (r5_vk_residency_status(tok2, out, sizeof(out)))
				Msg("- vk_residency status: %s", out);
			return;
		}

		u32 skip = 0;
		if (1 != sscanf(tok2, "%u", &skip))
		{
			InvalidSyntax();
			return;
		}
		r5_vk_residency_request(tok1, skip);
	}

	virtual void Info(TInfo& I)
	{
		xr_strcpy(I, "'<texture_name> <skip>', 'status <texture_name>', or 'auto'");
	}
};
} // namespace

void r5_register_console()
{
	CMD4(CCC_IntegerNoSave, "r__vkdebug_gbuffer", &r__vkdebug_gbuffer, 0, 11);
	CMD1(CCC_VK_Residency, "vk_residency");
	CMD4(CCC_Integer, "r__vk_grade_windowed", &r__vk_grade_windowed, 0, 1);
	CMD4(CCC_Float, "r__vk_streaming_budget", &r__vk_streaming_budget, 0.10f, 1.00f);
	CMD4(CCC_Integer, "r__vk_prewarm_ms", &r__vk_prewarm_ms, 0, 10000);
	CMD4(CCC_Integer, "r__vk_ram_payload_mb", &r__vk_ram_payload_mb, 0, 65536);
	CMD4(CCC_Integer, "r__vk_spot_atlas_pack", &r__vk_spot_atlas_pack, 0, 1);
	CMD4(CCC_Integer, "r__vk_split_submit", &r__vk_split_submit, 0, 3);
	CMD4(CCC_Integer, "r__vk_depth_ro", &r__vk_depth_ro, 0, 2);
}
