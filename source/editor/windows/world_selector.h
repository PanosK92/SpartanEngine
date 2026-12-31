/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

#include <string>
#include <vector>
#include "world/world.h"

class Editor;

class WorldSelector
{
public:
    static void Initialize(Editor* editor);
    static void Tick();

    static bool GetVisible();
    static void SetVisible(bool visibility);

    static const std::vector<spartan::WorldMetadata>& GetWorlds();
    static bool IsPinned(const std::string& file_path);
    static std::string LastOpenedLabel(const std::string& file_path);
    static int DrawCardMenu(const std::string& file_path, const std::string& title);
    static bool OpenWorld(const std::string& file_path);
};
