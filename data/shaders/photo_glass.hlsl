/*
Copyright(c) 2015-2026 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#include "common_vertex_processing.hlsl"

// which draw the glass in front belongs to, see Renderer::Pass_PhotoGlass
float main_ps(gbuffer_vertex vertex) : SV_Target0
{
    return (float)(vertex.motion_blur_id & 0x7fffffffu);
}
