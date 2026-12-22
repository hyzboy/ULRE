#pragma once

#include <hgl/render/planning/BatchPlanning.h>
#include <hgl/ecs/support/cull/BatchLayoutStaging.h>

static_assert(hgl::ecs::pass_prepare::kBatchSliceRowAlignment
              == hgl::ecs::BatchLayoutStaging::kSliceRowAlignment,
              "planning batch slice alignment must match ECS layout staging");
