/*
Copyright(c) 2015-2027 Panos Karabelas
Licensed under the Spartan Engine License. See license.md in the repository root.
https://github.com/PanosK92/SpartanEngine/blob/master/license.md
Commercial use requires written permission and negotiated payment terms.
*/

#ifndef SPARTAN_COMMON_RESOURCES
#define SPARTAN_COMMON_RESOURCES

static const uint THREAD_GROUP_COUNT_X = 8;
static const uint THREAD_GROUP_COUNT_Y = 8;
static const uint THREAD_GROUP_COUNT   = 64;

// every resource of every shader is declared in these files, a shader never declares its own
#include "shared_buffers.h"
#include "common_resources_gbuffer.hlsl"
#include "common_resources_pass.hlsl"
#include "common_resources_world.hlsl"
#include "common_resources_bindless.hlsl"
#include "common_resources_gpu_driven.hlsl"
#include "common_resources_features.hlsl"
#include "common_resources_buffers.hlsl"

#endif
