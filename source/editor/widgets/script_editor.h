/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once


#include "widget.h"
#include "imgui/text_editor.h"

class ScriptEditor : public Widget
{
public:
    ScriptEditor(Editor* editor);

    void OnTickVisible() override;

private:

    std::string script_file;

    ::TextEditor TextEditor;
};
