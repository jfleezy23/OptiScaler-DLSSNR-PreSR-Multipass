#pragma once

#include <imgui/imgui_internal.h>
#include <array>

namespace MenuWorkspace
{
enum class Page { General, Upscaling, NeuralRendering, FrameGeneration, Advanced, Tools, Diagnostics };

inline constexpr std::array<const char*, 7> Names {
    "General", "Upscaling", "Neural Rendering", "Frame Generation", "Advanced", "Tools", "Diagnostics"
};

inline void SetWindowBounds(const char* title, float scale)
{
    const auto* viewport = ImGui::GetMainViewport();
    if (viewport->WorkSize.x <= 0 || viewport->WorkSize.y <= 0)
        return;
    const ImVec2 inset { ImMin(12.0f * scale, viewport->WorkSize.x * 0.025f),
                         ImMin(12.0f * scale, viewport->WorkSize.y * 0.025f) };
    const ImVec2 available { viewport->WorkSize.x - 2 * inset.x, viewport->WorkSize.y - 2 * inset.y };
    const ImVec2 size { ImMin(940.0f * scale, available.x), ImMin(795.0f * scale, available.y) };
    const ImVec2 lo { viewport->WorkPos.x + inset.x, viewport->WorkPos.y + inset.y };
    const ImVec2 hi { lo.x + available.x - size.x, lo.y + available.y - size.y };
    const auto* old = ImGui::FindWindowByName(title);
    const ImVec2 pos = old ? ImVec2 { ImClamp(old->Pos.x, lo.x, hi.x), ImClamp(old->Pos.y, lo.y, hi.y) }
                           : ImVec2 { (lo.x + hi.x) * 0.5f, (lo.y + hi.y) * 0.5f };
    ImGui::SetNextWindowSize(size);
    ImGui::SetNextWindowPos(pos);
}

inline void Icon(ImDrawList* draw, int page, ImVec2 origin, float size, ImU32 color)
{
    auto p = [&](float x,float y) { return ImVec2(origin.x+x*size,origin.y+y*size); };
    auto line = [&](float x,float y,float a,float b) { draw->AddLine(p(x,y),p(a,b),color,1.5f); };
    switch (page)
    {
    case 0:
        draw->AddRect(p(.12f,.16f),p(.88f,.84f),color,size*.15f,0,1.5f);
        line(.35f,.16f,.35f,.84f); line(.5f,.4f,.72f,.4f); line(.5f,.6f,.65f,.6f); break;
    case 1:
        for (int i=0;i<3;++i) for (int j=0;j<2;++j)
            draw->AddCircle(p(.2f+i*.3f,.3f+j*.4f),size*.09f,color,12,1.5f);
        line(.28f,.3f,.42f,.7f); line(.28f,.7f,.42f,.3f);
        line(.58f,.3f,.72f,.7f); line(.58f,.7f,.72f,.3f); break;
    case 2:
        draw->AddRect(p(.12f,.46f),p(.54f,.88f),color,2,0,1.5f);
        line(.46f,.12f,.88f,.12f); line(.88f,.12f,.88f,.54f);
        line(.45f,.55f,.88f,.12f); break;
    case 3:
        draw->AddRect(p(.12f,.3f),p(.72f,.82f),color,2,0,1.5f);
        line(.3f,.16f,.88f,.16f); line(.88f,.16f,.88f,.65f);
        line(.35f,.45f,.52f,.55f); line(.52f,.55f,.35f,.65f); break;
    case 4:
        for (int i=0;i<3;++i) { float y=.25f+i*.25f; line(.12f,y,.88f,y);
            draw->AddCircleFilled(p(i==1?.35f:.65f,y),size*.08f,color); } break;
    case 5:
        // An open jaw, narrow shaft and rounded handle share the other glyphs' stroke.
        draw->PathLineTo(p(.64f,.10f)); draw->PathLineTo(p(.51f,.15f));
        draw->PathLineTo(p(.43f,.29f)); draw->PathLineTo(p(.46f,.43f));
        draw->PathLineTo(p(.14f,.75f));
        draw->PathBezierCubicCurveTo(p(.03f,.87f),p(.20f,.99f),p(.30f,.87f));
        draw->PathLineTo(p(.62f,.55f)); draw->PathLineTo(p(.76f,.57f));
        draw->PathLineTo(p(.89f,.48f)); draw->PathLineTo(p(.94f,.34f));
        draw->PathLineTo(p(.75f,.41f)); draw->PathLineTo(p(.60f,.27f));
        draw->PathLineTo(p(.64f,.10f)); draw->PathStroke(color,0,1.5f); break;
    default:
        line(.1f,.75f,.1f,.2f); line(.1f,.75f,.9f,.75f);
        line(.18f,.6f,.35f,.42f); line(.35f,.42f,.52f,.56f); line(.52f,.56f,.8f,.24f); break;
    }
}

inline void Navigation(Page& selected)
{
    // Keep all seven destinations reachable on small viewports and at large user-selected font sizes.
    const auto& style = ImGui::GetStyle();
    const float available = ImGui::GetContentRegionAvail().x;
    const float cell = (available - style.ItemSpacing.x * (Names.size() - 1)) / Names.size();
    constexpr const char* tiles[] = { "General", "Upscaling", "Neural\nRendering", "Frame\nGeneration",
                                      "Advanced", "Tools", "Diagnostics" };
    float minCell = 0;
    for (const char* name : tiles)
        minCell = ImMax(minCell, ImGui::CalcTextSize(name).x + 2 * style.FramePadding.x);
    if (cell < minCell)
    {
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::BeginCombo("##Page", Names[static_cast<int>(selected)]))
        {
            for (int i = 0; i < static_cast<int>(Names.size()); ++i)
            {
                const bool active = i == static_cast<int>(selected);
                if (ImGui::Selectable(Names[i], active))
                    selected = static_cast<Page>(i);
                if (active)
                    ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }
        return;
    }

    const float glyph = ImGui::GetFontSize();
    const float height = glyph * 3.6f + style.FramePadding.y * 2;
    ImGui::PushStyleVar(ImGuiStyleVar_ButtonTextAlign, { 0.5f, 0.94f });
    for (int i = 0; i < static_cast<int>(Names.size()); ++i)
    {
        if (i != 0)
            ImGui::SameLine();
        const bool active = i == static_cast<int>(selected);
        ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(active ? ImGuiCol_Header : ImGuiCol_ChildBg));
        if (ImGui::Button(tiles[i], { cell, height }))
            selected = static_cast<Page>(i);
        ImGui::PopStyleColor();
        const auto top = ImGui::GetItemRectMin();
        Icon(ImGui::GetWindowDrawList(), i == 1 ? 2 : i == 2 ? 1 : i,
             { top.x + (cell - glyph) * 0.5f, top.y + style.FramePadding.y },
             glyph, ImGui::GetColorU32(i == static_cast<int>(selected) ? ImGuiCol_CheckMark : ImGuiCol_Text));
        if (i == static_cast<int>(selected))
            ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                                ImGui::GetColorU32(ImGuiCol_CheckMark), style.FrameRounding);
    }
    ImGui::PopStyleVar();
}
} // namespace MenuWorkspace
