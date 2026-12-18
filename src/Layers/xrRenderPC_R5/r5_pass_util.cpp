#include "stdafx.h"
#include "r5_pass_util.h"

const char r5_fullscreen_vs_hlsl[] =
	"struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
	"VSOut main(uint vid : SV_VertexID)\n"
	"{\n"
	"    VSOut o;\n"
	"    float2 p = float2((vid << 1) & 2, vid & 2);\n"
	"    o.pos = float4(p * 2.0 - 1.0, 0.0, 1.0);\n"
	"    o.uv = float2(p.x, 1.0 - p.y);\n"
	"    return o;\n"
	"}\n";

void r5_pass_barrier(VkCommandBuffer cmd, const VkImageMemoryBarrier2* b, u32 count)
{
	VkDependencyInfo di{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
	di.imageMemoryBarrierCount = count;
	di.pImageMemoryBarriers = b;
	vkCmdPipelineBarrier2(cmd, &di);
}
