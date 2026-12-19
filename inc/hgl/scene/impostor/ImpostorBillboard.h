#pragma once

#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/ssbo/InstanceTransform.h>

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>

namespace hgl::scene::impostor
{
    /// 未启用 Depth 通道时，Impostor Billboard 的代理深度（模型局部轴向深度）。
    /// 该平面穿过当前视角的 framing.center；平面上的局部点 depth 恒为 0。
    inline constexpr float kImpostorPlanarLocalDepth = 0.0f;

    struct ImpostorBillboardCamera
    {
        glm::vec3 position{ 0.0f };
        /// 相机朝向场景的观察方向；仅正交相机用于反推观察者方向。
        glm::vec3 forward{ 0.0f, 1.0f, 0.0f };
        bool orthographic = false;
    };

    struct ImpostorBillboardQuad
    {
        ImpostorViewSelection selection;

        uint32_t layer = 0u;
        uint32_t blend_count = 0u;
        uint32_t blend_layers[3] = { 0u, 0u, 0u };
        float blend_weights[3] = { 1.0f, 0.0f, 0.0f };
        /// 为 false 时表示范围外默认回退真实模型，调用方不得绘制该 Billboard。
        bool draw_billboard = false;

        glm::vec3 world_center{ 0.0f };
        glm::vec3 world_right{ 0.0f };
        glm::vec3 world_up{ 0.0f };
        glm::vec3 world_direction{ 0.0f };
        float world_half_extent = 0.0f;

        /// 可直接写入 InstanceTransformRow（World 朝向 + World 尺寸）。
        glm::quat rotation{ 1.0f, 0.0f, 0.0f, 0.0f };
        glm::vec3 scale{ 0.0f };

        glm::vec3 local_center{ 0.0f };
        glm::vec3 local_right{ 0.0f };
        glm::vec3 local_up{ 0.0f };
        glm::vec3 local_direction{ 0.0f };
        float local_half_extent = 0.0f;
        float local_depth = kImpostorPlanarLocalDepth;
    };

    /// 按实际观察相机与模型变换选择视角并构造 Billboard 四边形。
    /// 仅支持正缩放且线性部分为旋转×均匀缩放的可逆变换；不支持的变换返回 false，
    /// 由调用方回退真实模型。
    /// 范围外策略为 FallbackToModel 时返回 true 但 draw_billboard=false，
    /// selection.fallback_to_model=true；NearestEdge 则返回最近合法采样层。
    bool BuildImpostorBillboardQuad(const ImpostorSnapshot &snapshot,
                                   const glm::mat4 &model_to_world,
                                   const ImpostorBillboardCamera &camera,
                                   ImpostorOutsidePolicy policy,
                                   ImpostorBillboardQuad &out,
                                   ImpostorStatusReason *out_reason = nullptr);

    /// 支持按需生成下未就绪视角的回退策略：默认 FallbackToModel；显式指定
    /// NearestReadyWithinAngle 时在最大角度误差内选用最近已就绪视角。
    bool BuildImpostorBillboardQuad(const ImpostorSnapshot &snapshot,
                                   const glm::mat4 &model_to_world,
                                   const ImpostorBillboardCamera &camera,
                                   ImpostorOutsidePolicy policy,
                                   ImpostorMissingViewPolicy missing_policy,
                                   float max_angle_deg,
                                   ImpostorBillboardQuad &out,
                                   ImpostorStatusReason *out_reason = nullptr);

    /// draw_billboard=false 时返回 false，且不修改 row。
    bool ApplyImpostorBillboardRow(const ImpostorBillboardQuad &quad,
                                  ssbo::InstanceTransformRow &row) noexcept;

    /// 用保存的捕获基与 half_extent 将模型局部点投影到当前层 UV（原点左上）。
    bool ProjectImpostorLocalToUV(const ImpostorCaptureView &view,
                                 const ImpostorViewFraming &framing,
                                 const glm::vec3 &local_pos,
                                 float &out_u,
                                 float &out_v) noexcept;

    /// 模型局部点沿捕获观察方向的线性轴向深度：
    /// depth = dot(framing.center - local_pos, view.direction)。
    float ComputeImpostorLocalDepth(const ImpostorCaptureView &view,
                                    const ImpostorViewFraming &framing,
                                    const glm::vec3 &local_pos) noexcept;
}
