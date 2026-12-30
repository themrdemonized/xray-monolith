#include "stdafx.h"

#include "dxApplicationRender.h"
#include "../../xrEngine/GameFont.h"

void draw_multiline_text(CGameFont* F, float fTargetWidth, LPCSTR pszText);

void dxApplicationRender::Copy(IApplicationRender& _in)
{
    *this = *(dxApplicationRender*)&_in;
}

void dxApplicationRender::LoadBegin()
{
    ll_hGeom.create(FVF::F_TL, dxRenderDeviceRender::Instance().Vertex.Buffer(), dxRenderDeviceRender::Instance().QuadIB);
    sh_progress.create("hud\\default", "ui\\ui_actor_loadgame_screen");
    hLevelLogo_Add.create("hud\\default", "ui\\ui_actor_widescreen_sidepanels.dds");

    ll_hGeom2.create(FVF::F_TL, dxRenderDeviceRender::Instance().Vertex.Buffer(), NULL);

    //Discord
    discord_gameinfo.loadscreen = true;

    // demonized: handled in separate thread
    /*if (psDeviceFlags2.test(rsDiscord))
        updateDiscordPresence();*/
}

void dxApplicationRender::destroy_loading_shaders()
{
    hLevelLogo.destroy();
    sh_progress.destroy();
    hLevelLogo_Add.destroy();

    //Discord
    discord_gameinfo.loadscreen = false;
    discord_gameinfo.ex_update = true;

    // demonized: handled in separate thread
    /*if (psDeviceFlags2.test(rsDiscord))
    {
        discord_gameinfo.ex_update = true;
        updateDiscordPresence();
    }*/
}

void dxApplicationRender::setLevelLogo(LPCSTR pszLogoName)
{
    if (pszLogoName && pszLogoName[0])
        hLevelLogo.create("hud\\default", pszLogoName);
    else
        hLevelLogo.destroy();
}

void dxApplicationRender::KillHW()
{
    ZeroMemory(&HW, sizeof(CHW));
}

u32 calc_progress_color(u32, u32, int, int);
extern bool use_reshade;
extern void render_reshade_effects();

void dxApplicationRender::load_draw_internal(CApplication& owner)
{
#if defined(USE_DX10) || defined(USE_DX11)
    //	TODO: DX10: remove this???
    RImplementation.rmNormal(RCache);
    RCache.set_RT(HW.pBaseRT);
    RCache.set_ZB(HW.pBaseZB);
#endif //	USE_DX10

#if defined(USE_DX10) || defined(USE_DX11)
    FLOAT ColorRGBA[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    RCache.ClearRT(RCache.get_RT(), ColorRGBA);
#else  //	USE_DX10
    CHK_DX(HW.pDevice->Clear(0, 0, D3DCLEAR_TARGET, D3DCOLOR_ARGB(0, 0, 0, 0), 1, 0));
#endif //	USE_DX10

    if (use_reshade)
        render_reshade_effects();

    if (!sh_progress)
    {
        return;
    }

#if defined(USE_DX10) || defined(USE_DX11)
    //	TODO: DX10: remove this
    //	FLOAT ColorRGBA[4] = {0.0f, 0.0f, 1.0f, 0.0f};
    //	RCache.ClearRT( RCache.get_RT(), ColorRGBA);
    //	RCache.ClearZB( RCache.get_ZB(), 1.0f, 0);
#endif //	USE_DX10

    float _w = (float)Device.dwWidth;
    float _h = (float)Device.dwHeight;
    bool b_ws = (_w / _h) > 1.34f;
    bool b_16x9 = b_ws && ((_w / _h) > 1.77f);
    float ws_k = (b_16x9) ? 0.75f : 0.8333f; //16:9 or 16:10
    float ws_w = b_ws ? (b_16x9 ? 171.0f : 102.6f) : 0.0f;

    float bw = 1024.0f;
    float bh = 768.0f;
    Fvector2 k;
    k.set(_w / bw, _h / bh);

    Fvector2 tsz;
    tsz.set(1024, 1024);
    Frect back_tex_coords;
    Frect back_coords;
    Fvector2 back_size;
    Fvector2 back_tex_size;

    static float offs = -0.5f;

    Fvector2 back_offset;
    if (b_ws)
        back_offset.set(ws_w * ws_k, 0.0f); //ws_w == 171
    else
        back_offset.set(0.0f, 0.0f);

    //progress bar

    back_tex_size.set(506, 4);
    back_size.set(506, 4);
    if (b_ws)
        back_size.x *= ws_k; //ws

    back_tex_coords.lt.set(0, 772);
    back_tex_coords.rb.add(back_tex_coords.lt, back_tex_size);

    back_coords.lt.set(260, 599);
    if (b_ws)
        back_coords.lt.x *= ws_k;
    back_coords.lt.add(back_offset);

    back_coords.rb.add(back_coords.lt, back_size);
    back_coords.lt.mul(k);
    back_coords.rb.mul(k);

    back_tex_coords.lt.x /= tsz.x;
    back_tex_coords.lt.y /= tsz.y;
    back_tex_coords.rb.x /= tsz.x;
    back_tex_coords.rb.y /= tsz.y;

    u32 Offset;
    u32 C = 0xffffffff;
    FVF::TL* pv = NULL;
    u32 v_cnt = 40;
    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(2 * (v_cnt + 1), ll_hGeom2.stride(), Offset);
    FVF::TL* _pv = pv;
    float pos_delta = back_coords.width() / v_cnt;
    float tc_delta = back_tex_coords.width() / v_cnt;
    u32 clr = C;

    for (u32 idx = 0; idx < v_cnt + 1; ++idx)
    {
        clr = calc_progress_color(idx, v_cnt, owner.load_stage, owner.max_load_stage);
        pv->set(back_coords.lt.x + pos_delta * idx + offs, back_coords.rb.y + offs, 0 + EPS_S, 1, clr,
                back_tex_coords.lt.x + tc_delta * idx, back_tex_coords.rb.y);
        pv++;
        pv->set(back_coords.lt.x + pos_delta * idx + offs, back_coords.lt.y + offs, 0 + EPS_S, 1, clr,
                back_tex_coords.lt.x + tc_delta * idx, back_tex_coords.lt.y);
        pv++;
    }
    VERIFY(u32(pv - _pv) == 2 * (v_cnt + 1));
    dxRenderDeviceRender::Instance().Vertex.Unlock(2 * (v_cnt + 1), ll_hGeom2.stride());

    RCache.set_Shader(sh_progress);
    RCache.set_Geometry(ll_hGeom2);
    RCache.Render(D3DPT_TRIANGLESTRIP, Offset, 2 * v_cnt);

    //background picture

    back_tex_size.set(1024, 768);
    back_size.set(1024, 768);
    if (b_ws)
        back_size.x *= ws_k; //ws

    back_tex_coords.lt.set(0, 0);
    back_tex_coords.rb.add(back_tex_coords.lt, back_tex_size);

    back_coords.lt.set(offs, offs);
    back_coords.lt.add(back_offset);
    back_coords.rb.add(back_coords.lt, back_size);

    back_coords.lt.mul(k);
    back_coords.rb.mul(k);
    draw_face(sh_progress, back_coords, back_tex_coords, tsz);

    if (b_ws) //draw additional frames (left&right)
    {
        //left
        back_size.set(ws_w * ws_k, 768.0f);

        if (b_16x9)
        {
            back_tex_coords.lt.set(0, 0);
            back_tex_coords.rb.set(128, 768);
        }
        else
        {
            back_tex_coords.lt.set(0, 0);
            back_tex_coords.rb.set(128, 768);
        }
        back_coords.lt.set(offs, offs);
        back_coords.rb.add(back_coords.lt, back_size);
        back_coords.lt.mul(k);
        back_coords.rb.mul(k);

        draw_face(hLevelLogo_Add, back_coords, back_tex_coords, tsz);

        //right
        if (b_16x9)
        {
            back_tex_coords.lt.set(128, 0);
            back_tex_coords.rb.set(256, 768);
        }
        else
        {
            back_tex_coords.lt.set(128, 0);
            back_tex_coords.rb.set(256, 768);
        }

        back_coords.lt.set(1024.0f - back_size.x + offs, offs);
        back_coords.rb.add(back_coords.lt, back_size);
        back_coords.lt.mul(k);
        back_coords.rb.mul(k);

        draw_face(hLevelLogo_Add, back_coords, back_tex_coords, tsz);
    }

    // Draw title
    VERIFY(owner.pFontSystem);
    owner.pFontSystem->Clear();
    owner.pFontSystem->SetColor(color_rgba(103, 103, 103, 255));
    owner.pFontSystem->SetAligment(CGameFont::alCenter);
    back_size.set(_w / 2, 622.0f * k.y);
    owner.pFontSystem->OutSet(back_size.x, back_size.y);
    // OutNext takes a printf format: pass text as "%s", a tip with '%' crashed vsprintf_s
    owner.pFontSystem->OutNext("%s", owner.ls_header);
    owner.pFontSystem->OutNext("");
    owner.pFontSystem->OutNext("%s", owner.ls_tip_number);

    float fTargetWidth = 600.0f * k.x * (b_ws ? 0.8f : 1.0f);
    draw_multiline_text(owner.pFontSystem, fTargetWidth, owner.ls_tip);

    owner.pFontSystem->OnRender();

    //draw level-specific screenshot
    if (hLevelLogo)
    {
        Frect r;
        r.lt.set(0, 173);

        if (b_ws)
            r.lt.x *= ws_k;
        r.lt.add(back_offset);

        r.lt.x += offs;
        r.lt.y += offs;
        back_size.set(1024, 399);

        if (b_ws)
            back_size.x *= ws_k; //ws 0.625

        r.rb.add(r.lt, back_size);
        r.lt.mul(k);
        r.rb.mul(k);
        Frect logo_tex_coords;
        logo_tex_coords.lt.set(0, 0);
        logo_tex_coords.rb.set(1.0f, 0.77926f);

        draw_face(hLevelLogo, r, logo_tex_coords, Fvector2().set(1, 1));
    }
}

void dxApplicationRender::draw_face(ref_shader& sh, Frect& coords, Frect& tex_coords, const Fvector2& tsz)
{
    u32 Offset;
    u32 C = 0xffffffff;
    FVF::TL* pv = NULL;

    tex_coords.lt.x /= tsz.x;
    tex_coords.lt.y /= tsz.y;
    tex_coords.rb.x /= tsz.x;
    tex_coords.rb.y /= tsz.y;

    pv = (FVF::TL*)dxRenderDeviceRender::Instance().Vertex.Lock(4, ll_hGeom.stride(), Offset);
    pv->set(coords.lt.x, coords.rb.y, C, tex_coords.lt.x, tex_coords.rb.y);
    pv++;
    pv->set(coords.lt.x, coords.lt.y, C, tex_coords.lt.x, tex_coords.lt.y);
    pv++;
    pv->set(coords.rb.x, coords.rb.y, C, tex_coords.rb.x, tex_coords.rb.y);
    pv++;
    pv->set(coords.rb.x, coords.lt.y, C, tex_coords.rb.x, tex_coords.lt.y);
    pv++;
    dxRenderDeviceRender::Instance().Vertex.Unlock(4, ll_hGeom.stride());

    RCache.set_Shader(sh);
    RCache.set_Geometry(ll_hGeom);
    RCache.Render(D3DPT_TRIANGLELIST, Offset, 0, 4, 0, 2);
}

u32 calc_progress_color(u32 idx, u32 total, int stage, int max_stage)
{
    float kk = (float(stage + 1) / float(max_stage)) * (total);
    float f = 1 / (exp((float(idx) - kk) * 0.5f) + 1.0f);

    return color_argb_f(f, 1.0f, 1.0f, 1.0f);
}

#define IsSpace(ch) ((ch) == ' ' || (ch) == '\t' || (ch) == '\r' || (ch) == '\n' || (ch) == ',' || (ch) == '.' || (ch) == ':' || (ch) == '!')

void parse_word(LPCSTR str, CGameFont* font, float& length, LPCSTR& next_word)
{
    length = 0.0f;
    while (*str && !IsSpace(*str))
    {
        //		length  += font->GetCharTC(*str).z;
        length += font->SizeOf_(*str);
        ++str;
    }
    next_word = (*str) ? str + 1 : str;
}

void draw_multiline_text(CGameFont* F, float fTargetWidth, LPCSTR pszText)
{
    if (!pszText || xr_strlen(pszText) == 0)
        return;

    if (F->IsMultibyte())
    {
        // CGameFont queues at most 1023 bytes per line. Keep UTF-8 characters intact.
        const auto out_line = [F](LPCSTR text, size_t length)
        {
            do
            {
                size_t count = _min(length, sizeof(string1024) - 1);
                if (count < length)
                {
                    while (count > 1 && (static_cast<u8>(text[count]) & 0xc0) == 0x80)
                        --count;
                }
                F->OutNext("%.*s", static_cast<int>(count), text);
                text += count;
                length -= count;
            } while (length);
        };

        u16 markers[MAX_MB_CHARS];
        LPCSTR begin = pszText;
        for (LPCSTR end = pszText;; ++end)
        {
            const bool escaped_newline = end[0] == '\\' && end[1] == 'n';
            if (*end && *end != '\n' && *end != '\r' && !escaped_newline)
                continue;

            // Reuse the multibyte wrapping and kinsoku rules used by CUILines.
            const xr_string paragraph(begin, end - begin);
            const u16 count = F->SplitByWidth(markers, MAX_MB_CHARS, fTargetWidth, paragraph.c_str());
            size_t from = 0;
            for (u16 i = 0; i < count; ++i)
            {
                out_line(paragraph.c_str() + from, markers[i] - from);
                from = markers[i];
            }
            out_line(paragraph.c_str() + from, paragraph.size() - from);

            if (!*end)
                break;
            if (escaped_newline || (*end == '\r' && end[1] == '\n'))
                ++end;
            begin = end + 1;
        }
        return;
    }

    LPCSTR ch = pszText;
    float curr_word_len = 0.0f;
    LPCSTR next_word = NULL;

    float curr_len = 0.0f;
    string512 buff;
    buff[0] = 0;
    // lines go out as OutNext("%s", buff): the tip is text, not a format
    while (*ch)
    {
        parse_word(ch, F, curr_word_len, next_word);
        if (curr_len > 0.0f && curr_len + curr_word_len > fTargetWidth)
        {
            // the line is full: print it, the word starts the next one
            F->OutNext("%s", buff);
            curr_len = 0.0f;
            buff[0] = 0;
            continue;
        }
        // a word longer than the line buffer is split across lines
        const size_t used = xr_strlen(buff);
        const size_t word = size_t(next_word - ch);
        const size_t count = _min(word, sizeof(buff) - 1 - used);
        strncpy_s(buff + used, sizeof(buff) - used, ch, count);
        ch += count;
        curr_len += curr_word_len;
        if (count < word)
        {
            F->OutNext("%s", buff);
            curr_len = 0.0f;
            buff[0] = 0;
        }
    }
    if (buff[0])
        F->OutNext("%s", buff);
}
