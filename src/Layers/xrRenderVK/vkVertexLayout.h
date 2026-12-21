// vkVertexLayout.h : D3DVERTEXELEMENT9 to VkPipelineVertexInputState builder.
// Matches vertex element semantics to SPIR-V input locations via spirv-reflect.

#pragma once

#include <vulkan/vulkan.h>
#include <spirv_reflect.h>
#include "vkVertexInput.h"

class VK_VertexLayout
{
public:
    // Outcome of a layout build.
    //   Ok               every input the VS declares was fed.
    //   MissingOptional  the pipeline is still valid Vulkan, but a VS input is unfed (or reflection or
    //                    declaration is empty on one side): R4 tolerates the same. Without
    //                    vertexAttributeRobustness each unfed input gets a placeholder attribute (one
    //                    32-bit component of its base type, offset 0 of stream 0, the only stream the draw
    //                    is guaranteed to bind), because Vulkan rejects a pipeline whose VS has a Location
    //                    with no attribute description (VUID-VkGraphicsPipelineCreateInfo-Input-07904).
    //                    The input then reads stream 0's data, not its own. With
    //                    vertexAttributeRobustness no placeholder is added and the input reads (0,0,0,1),
    //                    as in D3D11. Logged.
    //   HardIncompatible a fed attribute would be invalid or wrong in a way no pipeline can be built
    //                    around: an unmapped declaration type, a float/int base-type mismatch with the
    //                    shader input, or a location past maxVertexInputAttributes. Also, without
    //                    vertexAttributeRobustness: an empty declaration or an unfed input that cannot get
    //                    a placeholder (VUID-07904), and a signedness coercion to A2B10G10R10_SINT where
    //                    that vertex fetch is unsupported. The out arrays are meaningless; the caller must
    //                    not create a pipeline (VUID-vkCreateGraphicsPipelines-pVertexInputState / 08733
    //                    family).
    enum class Result
    {
        Ok,
        MissingOptional,
        HardIncompatible,
    };

    // Builds VkPipelineVertexInputStateCreateInfo from:
    // - vs_inputs: semantics the VS declares, as captured at reflection time and stored on SVS::signature
    //   (the reflection module is destroyed by pipeline-creation time, so this is the only surviving
    //   description of the VS inputs)
    // - d3d_elements: vertex declaration from FVisual/FSkinned/etc.
    // - out_bindings, out_attribs: caller-provided storage
    // - debug_name: names the shader in a failure message
    //
    // Declaration elements the VS does not read are skipped, matching what CreateInputLayout tolerates.
    static Result BuildEx(
        const xr_vector<VK_VertexInput>& vs_inputs,
        const D3DVERTEXELEMENT9* d3d_elements,
        xr_vector<VkVertexInputBindingDescription>& out_bindings,
        xr_vector<VkVertexInputAttributeDescription>& out_attribs,
        LPCSTR debug_name = nullptr);

    // Log-free predicates over the element -> input match BuildEx makes, for callers that must decide
    // without building or logging (the pre-warm walk, the pipeline prewarm path). They share BuildEx's
    // tables, so they cannot drift from it.
    //   DeclContradictsVS  an element BuildEx refuses outright: an unmapped declaration type, or an
    //                      int/float mismatch with the input it feeds. TRUE means the pairing is a
    //                      cross-product artefact that no correct draw uses.
    //   FirstUnfedInput    the first VS input no element feeds, nullptr when every input is fed.

    static bool DeclContradictsVS(const xr_vector<VK_VertexInput>& vs_inputs, const D3DVERTEXELEMENT9* els);
    static const VK_VertexInput* FirstUnfedInput(const xr_vector<VK_VertexInput>& vs_inputs, const D3DVERTEXELEMENT9* els);
};
