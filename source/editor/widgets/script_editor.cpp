/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "pch.h"
#include <filesystem>
#include "script_editor.h"
#include "imgui/text_editor.h"
#include "resource/resource_cache.h"
#include "world/entity.h"
#include "world/world.h"
#include "world/components/script.h"

using namespace spartan;

ScriptEditor::ScriptEditor(Editor* editor)
    :Widget(editor)
{
    m_title           = "Script Editor";
    m_flags           = ImGuiWindowFlags_NoScrollbar;
    m_visible         = false;
    m_toolbar_order   = 11;
    m_toolbar_icon    = static_cast<int>(IconType::Script);
    m_alpha           = 1.0f;

    TextEditor.SetLanguageDefinition(TextEditor::LanguageDefinition::Lua());
    TextEditor.SetReadOnly(false);
}

void ScriptEditor::OnTickVisible()
{
    ImVec2 content_region = ImGui::GetContentRegionAvail();
    ImVec2 size           = ImVec2(content_region.x * 0.25f, content_region.y);

    if (ImGui::Button("Reload"))
    {
        for (Entity* Entity : World::GetEntities())
        {
            if (Script* script = Entity->GetComponent<Script>())
            {
                if (script->file_path != script_file)
                {
                    continue;
                }

                script->LoadScriptFile(script->file_path);
            }
        }
    }

    ImGui::SameLine();

    if (ImGui::Button("Open"))
    {
        FileSystem::OpenUrl(script_file);
    }

    ImGui::SameLine();

    ImGui::TextColored(ImVec4(1.0f, 0.0f, 0.0f, 1.0f), "VSCode with sumneko's Lua extension is the preferred lua-editor");


    if (ImGui::BeginChild("##script_selector_source", size, ImGuiChildFlags_Borders))
    {
        for (const auto& directory : std::filesystem::recursive_directory_iterator(std::filesystem::current_path()))
        {
            if (!directory.is_directory() && directory.path().extension() == ".lua")
            {
                if (ImGui::Selectable(directory.path().stem().string().c_str()))
                {
                    script_file = directory.path().string();
                    std::string script_contents;
                    FileSystem::ReadFile(script_file, script_contents);

                    TextEditor.SetText(script_contents);
                }
            }
        }
    }


    ImGui::EndChild();

    ImGui::SameLine();

    if (!FileSystem::Exists(script_file))
    {
        return;
    }

    TextEditor.Render("Script Editor", ImGui::GetContentRegionAvail(), true);
}
