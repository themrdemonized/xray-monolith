#include "pch_script.h"
#include "UIStatic.h"
#include "UIAnimatedStatic.h"
#include "UI3dStatic.h"
#include "script_game_object.h"

using namespace luabind;

#pragma optimize("s", on)

void CUIStatic::script_register(lua_State* L)
{
    module(L)
        [class_<CUILines>("CUILines")
             .def("SetFont", &CUILines::SetFont)
             .def("SetText", &CUILines::SetText)
             .def("SetTextST", &CUILines::SetTextST)
             .def("GetText", &CUILines::GetText)
             .def("SetElipsis", &CUILines::SetEllipsis)
             .def("SetTextColor", &CUILines::SetTextColor),

         class_<CUIStatic, CUIWindow>("CUIStatic")
             .def(constructor<>())
             .def("SetTextureColor", &CUIStatic::SetTextureColor)
             .def("GetTextureColor", &CUIStatic::GetTextureColor)
             .def("AdjustHeightToText", &CUIStatic::AdjustHeightToText)
             .def("AdjustWidthToText", &CUIStatic::AdjustWidthToText)
             .def("GetStretchTexture", &CUIStatic::GetStretchTexture)
             .def("TextControl", &CUIStatic::TextItemControl)
             .def("InitTexture", &CUIStatic::InitTexture)
             .def("InitTextureEx", &CUIStatic::InitTextureEx)
             .def("SetTextureRect", &CUIStatic::SetTextureRect_script)
             .def("SetStretchTexture", &CUIStatic::SetStretchTexture)
             .def("SetCoverTexture", &CUIStatic::SetCoverTexture)
             .def("GetCoverTexture", &CUIStatic::GetCoverTexture)
             .def("GetTextureRect", &CUIStatic::GetTextureRect_script)
             .def("EnableHeading", &CUIStatic::EnableHeading)
             .def("GetHeading", &CUIStatic::GetHeading)
             .def("SetHeading", &CUIStatic::SetHeading)
             .def("SetHeadingPivot", &CUIStatic::SetHeadingPivot)
             .def("ResetHeadingPivot", &CUIStatic::ResetHeadingPivot)
             .def("SetLineTo", &CUIStatic::SetLineTo)
             .def("SetConstHeading", &CUIStatic::SetConstHeading)
             .def("GetConstHeading", &CUIStatic::GetConstHeading)
             .def("SetColorAnimation", &CUIStatic::SetColorAnimation)
             .def("ResetColorAnimation", &CUIStatic::ResetColorAnimation)
             .def("RemoveColorAnimation", &CUIStatic::RemoveColorAnimation)
             .def("SetOnlyHeadingPivot", &CUIStatic::SetOnlyHeadingPivot)
             .def("GetOnlyHeadingPivot", &CUIStatic::GetOnlyHeadingPivot)
             .def("SetOnlyHeadingOffset", &CUIStatic::SetOnlyHeadingOffset)
             .def("GetOnlyHeadingOffset", &CUIStatic::GetOnlyHeadingOffset),

         class_<CUITextWnd, CUIWindow>("CUITextWnd")
             .def(constructor<>())
             .def("AdjustHeightToText", &CUITextWnd::AdjustHeightToText)
             .def("AdjustWidthToText", &CUITextWnd::AdjustWidthToText)
             .def("SetText", &CUITextWnd::SetText)
             .def("SetTextST", &CUITextWnd::SetTextST)
             .def("GetText", &CUITextWnd::GetText)
             .def("SetFont", &CUITextWnd::SetFont)
             .def("GetFont", &CUITextWnd::GetFont)
             .def("SetTextColor", &CUITextWnd::SetTextColor)
             .def("GetTextColor", &CUITextWnd::GetTextColor)
             .def("SetTextComplexMode", &CUITextWnd::SetTextComplexMode)
             .def("SetTextAlignment", &CUITextWnd::SetTextAlignment)
             .def("SetVTextAlignment", &CUITextWnd::SetVTextAlignment)
             .def("SetEllipsis", &CUITextWnd::SetEllipsis)
             .def("SetTextOffset", &CUITextWnd::SetTextOffset)
             //antglobes
             .def("GetTextWidth", &CUITextWnd::GetTextWidth)
             .def("GetTextHeight", &CUITextWnd::GetTextHeight)
             .def("GetTextSize", &CUITextWnd::GetTextSize),
         //		.def("",					&CUITextWnd::)

         class_<CUI3dStatic, CUIStatic>("CUI3dStatic")
             .def(constructor<>())
             .def("SetObject", &CUI3dStatic::SetObject)
             .def("SetVisual", &CUI3dStatic::SetVisual)
             .def("SetRotation", &CUI3dStatic::SetRotation)
             .def("SetScale", &CUI3dStatic::SetScale),

         class_<CUISleepStatic, CUIStatic>("CUISleepStatic")
             .def(constructor<>())];
}
