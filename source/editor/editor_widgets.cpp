/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

//= INCLUDES ========================
#include "pch.h"
#include "editor.h"
#include "widgets/style.h"
#include "widgets/progress_dialog.h"
#include "widgets/viewport.h"
#include "widgets/world_viewer.h"
#include "widgets/world_environment.h"
#include "widgets/properties.h"
#include "widgets/console.h"
#include "widgets/asset_browser.h"
#include "widgets/sequencer.h"
#include "widgets/video_recorder.h"
#include "widgets/profiler.h"
#include "widgets/memory_viewer.h"
#include "widgets/resource_viewer.h"
#include "widgets/shader_editor.h"
#include "widgets/script_editor.h"
#include "widgets/terrain_editor.h"
#include "widgets/render_options.h"
#include "widgets/texture_viewer.h"
#include "widgets/mesh_doctor_widget.h"
#include "widgets/tree_creator.h"
#include "widgets/game_builder.h"
#include "widgets/project_health_widget.h"
#include "widgets/visual_script_editor.h"
#include "widgets/documentation.h"
#include "mcp/mcp_assistant.h"
//===================================

void Editor::RegisterWidgets()
{
    AddWidget<Style>();
    AddWidget<ProgressDialog>();
    AddWidget<Viewport>();
    AddWidget<WorldViewer>();
    AddWidget<WorldEnvironment>();
    AddWidget<Properties>();
    AddWidget<Console>();
    AddWidget<AssetBrowser>();
    AddWidget<Sequencer>();
#if defined(_WIN32)
    AddWidget<VideoRecorder>();
#endif
    AddWidget<Profiler>();
    AddWidget<MemoryViewer>();
    AddWidget<ResourceViewer>();
    AddWidget<ShaderEditor>();
    AddWidget<ScriptEditor>();
    AddWidget<TerrainEditor>();
    AddWidget<RenderOptions>();
    AddWidget<TextureViewer>();
    AddWidget<MeshDoctor>();
    AddWidget<TreeCreator>();
    AddWidget<GameBuilder>();
    AddWidget<VisualScriptEditor>();
    AddWidget<ProjectHealthWidget>();
    AddWidget<Documentation>();
    AddWidget<McpAssistant>();
}
