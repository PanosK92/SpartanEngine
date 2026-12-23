/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#pragma once

//= INCLUDES ==========
#include "mesh_doctor.h"
//=====================

// reads the geometry of a gltf or glb file and writes a lighter one back into it
//
// only vertex and index data is replaced. nodes, materials, animations, skins and everything else go through as they
// are, so whatever refers to a part by name or number still finds it
namespace mesh_doctor::gltf_file
{
    // the files a gltf keeps its data in, relative to the working directory, empty for a glb
    std::vector<std::string> buffer_paths(const std::string& path);
    bool load(const std::string& path, Model& model, std::string& error);
    // reads model.source, writes model.path
    bool save(const Model& model, const Treatment& treatment, std::string& error);
}
