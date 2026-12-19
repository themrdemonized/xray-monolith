// vkVertexInput.h : reflected vertex-shader input description.
//
// Split out of vkConstantTable.h so that shared xrRender headers can name the
// type without pulling in spirv_reflect.h. SH_Atomic.h stores a vector of these
// on SVS under USE_VK.
//
// The semantic is copied, not pointed at: it is reflected out of a
// SpvReflectShaderModule that gets destroyed when parsing returns, so anything
// holding a SpvReflectInterfaceVariable* outlives its own storage.

#pragma once

struct VK_VertexInput
{
    shared_str semantic;    // "TEXCOORD0", "POSITION", ... as DXC emits it
    u32        location = 0;
    // SpvReflectFormat of the input; its values are VkFormat's. Kept so the
    // layout builder can check the declaration's base type against what the
    // shader reads - r3 static VS inputs are int2/int4 (compressed vertices
    // fed by SHORT2/SHORT4 = *_SINT), and a float format feeding an int input
    // is invalid with no visual symptom, just garbage attributes.
    u32        format = 0;  // VK_FORMAT_UNDEFINED when unknown
};
