// vkDepthLayoutPlan.h : which layout the scene depth image takes for each use.
//
// Pure functions with no Vulkan include, so the offline selftest checks the same code the renderer runs.
//
// A depth target can rest between scopes in a layout that graphics shaders sample and that is also legal as a
// read-only depth attachment: DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL ("read-stencil-attach" below). Depth
// is read-only in it while stencil stays an attachment, because the lighting scopes write stencil markers. A
// scope that needs no depth write binds the target in that layout, and a scope that binds nothing leaves it
// there, which removes the attachment <-> sampled barrier pair around every scope in between.
//
// Compute readers and the upscaler adapters name SHADER_READ_ONLY_OPTIMAL, so a compute read still moves the
// image there.

#pragma once

namespace vk_depth
{
// What a scope asks of its depth attachment.
enum class Use : unsigned char
{
	Write, // the scope may write depth (today's attachment layout)
	Read   // the scope only tests depth
};

// Who needs the image in a layout.
enum class Want : unsigned char
{
	Attach,         // a rendering scope binds it
	SampleGraphics, // a graphics descriptor reads it; also where it rests when no scope binds it
	SampleCompute   // a compute shader or the upscaler reads it
};

enum class Layout : unsigned char
{
	AttachRW,          // DEPTH_STENCIL_ATTACHMENT_OPTIMAL
	ReadStencilAttach, // DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
	ShaderRead         // SHADER_READ_ONLY_OPTIMAL
};

// The use a scope open actually gets. Read only for a target opted into read-only rest, never while a depth
// CLEAR is armed (a clear load op is illegal in a read-only layout), and never after a draw already needed a
// depth write in this view this frame (`denied`).
constexpr Use Resolve(bool ro_rest, Use requested, bool clearing, bool denied)
{
	return (ro_rest && requested == Use::Read && !clearing && !denied) ? Use::Read : Use::Write;
}

// The layout a depth image must be in for `want`, given the scope's effective use. A target that is not opted
// in has the two states it always had: attachment and shader-read.
constexpr Layout LayoutFor(bool ro_rest, Want want, Use effective)
{
	if (!ro_rest)
		return want == Want::Attach ? Layout::AttachRW : Layout::ShaderRead;
	switch (want)
	{
	case Want::Attach:         return effective == Use::Read ? Layout::ReadStencilAttach : Layout::AttachRW;
	case Want::SampleGraphics: return Layout::ReadStencilAttach;
	case Want::SampleCompute:  return Layout::ShaderRead;
	}
	return Layout::ShaderRead;
}
} // namespace vk_depth
