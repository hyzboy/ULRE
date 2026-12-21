#pragma once

#include<hgl/CoreType.h>
#include<hgl/render/contracts/BufferAnnotation.h>
#include<cstddef>

namespace hgl::scene::ssbo
{
    /// 通用 GPU 批量实例变换行（64B，16B 对齐）。
    ///
    /// 本行是实例变换的 CPU/GPU 共用 ABI：实例由 GPU 顶点阶段根据当前相机和
    /// viewport 求值，不保存 CPU 生成的 4x4 世界矩阵。
    ///
    /// 字段语义：
    ///   position    : 实例原点世界坐标（xyz）
    ///   rotation    : 四元数 (x,y,z,w)，World 朝向模式下使用；FaceCamera/ScreenParallel/AxisLocked
    ///                 模式下忽略；VelocityAligned 模式下 xyz 表示行进方向向量，w 忽略
    ///   scale       : 本地三轴缩放；FixedPixelSize 模式尺寸由 pixel_size 决定
    ///   pixel_size  : 每实例二维像素宽高；仅 FixedPixelSize 模式有效
    ///   texture_layer: 可选的 Texture2DArray 层号（与实例一一对应）
    ///   flags       : 保留，当前必须写 0
    struct alignas(16) HGL_SSBO_ROW InstanceTransformRow
    {
        float    position[3]   = { 0.0f, 0.0f, 0.0f };
        float    _pad_pos      = 0.0f;

        float    rotation[4]   = { 0.0f, 0.0f, 0.0f, 1.0f };
        float    scale[3]      = { 1.0f, 1.0f, 1.0f };
        float    _pad_scale    = 0.0f;

        float    pixel_size[2] = { 32.0f, 32.0f };
        uint32_t texture_layer = 0u;
        uint32_t flags         = 0u;
    };

    static_assert(sizeof(InstanceTransformRow) == 64u, "InstanceTransformRow must be 64 bytes");
    static_assert(alignof(InstanceTransformRow) == 16u, "InstanceTransformRow must be 16-byte aligned");
    static_assert(offsetof(InstanceTransformRow, position) == 0u);
    static_assert(offsetof(InstanceTransformRow, rotation) == 16u);
    static_assert(offsetof(InstanceTransformRow, scale) == 32u);
    static_assert(offsetof(InstanceTransformRow, pixel_size) == 48u);
    static_assert(offsetof(InstanceTransformRow, texture_layer) == 56u);
    static_assert(offsetof(InstanceTransformRow, flags) == 60u);

    /// 批次级朝向策略（与尺寸策略独立；不是逐实例配置）。
    enum class InstanceOrientationMode : uint32_t
    {
        World = 0,              ///< 使用实例 rotation 的普通世界朝向
        FaceCameraLocalY = 1,   ///< 绕实例中心旋转，使模型本地 +Y 正面朝向相机
        ScreenParallel = 2,     ///< +Y 始终对齐相机朝向（所有实例平行于屏幕）
        AxisLocked = 3,         ///< +Y 朝向相机在水平面的投影，本地 +Z 锁定世界 +Z
        VelocityAligned = 4     ///< +Y 对齐每实例行进方向（写入 rotation[0..2] 向量）
    };

    /// 批次级尺寸策略（与朝向策略独立；不是逐实例配置）。
    enum class InstanceSizeMode : uint32_t
    {
        World = 0,          ///< 使用实例的基础 TRS 缩放
        FixedPixelSize = 1  ///< 使用实例 pixel_size 的通用屏幕像素尺寸
    };

    /// 批次级运动归属；静态批次可进入静态阴影/空间缓存，动态批次不进入静态缓存。
    enum class InstanceBatchMobility : uint32_t
    {
        Static = 0,
        Dynamic = 1
    };

    /// 批次变换配置。分辨率、相机矩阵由绘制上下文给 shader，不在实例数据中重复。
    struct InstanceTransformBatchConfig
    {
        InstanceOrientationMode orientation = InstanceOrientationMode::World;
        InstanceSizeMode        size         = InstanceSizeMode::World;
        InstanceBatchMobility   mobility     = InstanceBatchMobility::Static;

        /// 几何局部参考半范围（X/Y，单位：几何本地单位）。
        /// 仅 FixedPixelSize 有意义：本地 X 半宽与 Z 半高（+Y 为正面）
        /// 对应当前实例 pixel_size 的屏幕像素宽高。XZ 平面单位四边形取 (1,1)。
        float reference_extent[2] = { 1.0f, 1.0f };
    };

    enum class InstanceTransformModeStatus : uint32_t
    {
        Ok = 0,
        UnsupportedCombination,
        InvalidReferenceExtent,
        InvalidPixelSize
    };

    /// 朝向与尺寸策略正交；所有已知朝向均支持 World 与 FixedPixelSize 两种尺寸。
    inline bool IsSupportedInstanceTransformMode(
        const InstanceOrientationMode orientation,
        const InstanceSizeMode size) noexcept
    {
        if (size != InstanceSizeMode::World && size != InstanceSizeMode::FixedPixelSize)
            return false;

        switch (orientation)
        {
        case InstanceOrientationMode::World:
        case InstanceOrientationMode::FaceCameraLocalY:
        case InstanceOrientationMode::ScreenParallel:
        case InstanceOrientationMode::AxisLocked:
        case InstanceOrientationMode::VelocityAligned:
            return true;
        default:
            return false;
        }
    }

    /// 验证批次模式和参数。非法模式/参数必须在创建批次或绘制前明确拒绝，
    /// 不得静默退回为另一套变换语义。
    inline InstanceTransformModeStatus ValidateInstanceTransformBatch(
        const InstanceTransformBatchConfig &config) noexcept
    {
        if (!IsSupportedInstanceTransformMode(config.orientation, config.size))
            return InstanceTransformModeStatus::UnsupportedCombination;

        if (config.size == InstanceSizeMode::FixedPixelSize)
        {
            if (!(config.reference_extent[0] > 0.0f)
             || !(config.reference_extent[1] > 0.0f))
                return InstanceTransformModeStatus::InvalidReferenceExtent;
        }

        return InstanceTransformModeStatus::Ok;
    }

    inline const char *GetInstanceTransformModeStatusName(
        const InstanceTransformModeStatus status) noexcept
    {
        switch (status)
        {
        case InstanceTransformModeStatus::Ok:                         return "Ok";
        case InstanceTransformModeStatus::UnsupportedCombination:     return "UnsupportedCombination";
        case InstanceTransformModeStatus::InvalidReferenceExtent:     return "InvalidReferenceExtent";
        case InstanceTransformModeStatus::InvalidPixelSize:           return "InvalidPixelSize";
        default:                                                      return "Unknown";
        }
    }

    /// 每实例像素尺寸校验；非正/NaN 不合法。
    inline bool IsValidInstancePixelSize(const InstanceTransformRow &row) noexcept
    {
        return row.pixel_size[0] > 0.0f && row.pixel_size[1] > 0.0f;
    }
}//namespace hgl::scene::ssbo
