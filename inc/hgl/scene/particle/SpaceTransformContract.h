#pragma once

#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<glm/gtc/matrix_transform.hpp>
#include<cstdint>
#include<cmath>

namespace hgl::scene::particle
{
    /// 变换所在的空间域。发射器/对象局部空间的轴与场景层级一致，均为引擎 Z-up 右手系。
    enum class TransformSpace : uint8_t
    {
        ObjectLocal = 0,
        EmitterLocal,
        World,
        View,
        Clip
    };

    /// 一个刚体/仿射父变换及其瞬时运动。速度均在世界空间表达，角速度单位为 rad/s。
    struct EmitterMotion
    {
        glm::mat4 world{1.0f};
        glm::vec3 linear_velocity{0.0f};
        glm::vec3 angular_velocity{0.0f};
    };

    inline bool IsFinite(const glm::vec3 &v) noexcept
    {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
    }

    inline bool IsFinite(const glm::quat &q) noexcept
    {
        return std::isfinite(q.w) && std::isfinite(q.x) && std::isfinite(q.y) && std::isfinite(q.z);
    }

    /// 位置用齐次向量并包含平移；w=1 时得到点，w=0 时只应用线性部分。
    inline glm::vec4 TransformPosition(const glm::mat4 &transform, const glm::vec4 &position) noexcept
    {
        return transform * position;
    }

    /// 方向、速度等向量只受线性部分影响，不叠加平移，也不暗中归一化。
    inline glm::vec3 TransformDirection(const glm::mat4 &transform, const glm::vec3 &direction) noexcept
    {
        return glm::mat3(transform) * direction;
    }

    inline glm::vec3 TransformVelocity(const glm::mat4 &transform, const glm::vec3 &velocity) noexcept
    {
        return TransformDirection(transform, velocity);
    }

    /// 法线必须使用逆转置线性矩阵；奇异矩阵无法定义余切空间，显式返回零向量。
    inline glm::vec3 TransformNormal(const glm::mat4 &transform, const glm::vec3 &normal) noexcept
    {
        const glm::mat3 linear(transform);
        const float det = glm::determinant(linear);
        if (!std::isfinite(det) || std::abs(det) < 1e-12f)
            return glm::vec3(0.0f);

        return glm::transpose(glm::inverse(linear)) * normal;
    }

    /// 旋转在两个空间中按 q_world * q_local * inverse(q_world) 共轭转换。
    inline glm::quat TransformRotation(const glm::mat4 &frame, const glm::quat &rotation) noexcept
    {
        const glm::mat3 basis(frame);
        const float det = glm::determinant(basis);
        if (!IsFinite(rotation) || !std::isfinite(det) || std::abs(det) < 1e-12f)
            return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);

        // 正交化列轴后再共轭：glm::quat_cast 对镜像矩阵不成立，但 O*R*O^-1 仍是纯旋转。
        glm::vec3 x = basis[0];
        const float lx = glm::length(x);
        if (!(lx > 1e-12f))
            return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
        x /= lx;
        glm::vec3 y = basis[1] - x * glm::dot(basis[1], x);
        const float ly = glm::length(y);
        if (!(ly > 1e-12f))
            return glm::quat(1.0f, 0.0f, 0.0f, 0.0f);
        y /= ly;
        glm::vec3 z = glm::cross(x, y) * (det < 0.0f ? -1.0f : 1.0f);
        const glm::mat3 orthonormal(x, y, z);

        const glm::quat q = glm::normalize(rotation);
        const glm::mat3 rotation_matrix = glm::mat3_cast(q);
        const glm::mat3 result = orthonormal * rotation_matrix * glm::transpose(orthonormal);
        return glm::normalize(glm::quat_cast(result));
    }

    /// 场景层级顺序固定为 parent_world * local，不允许各系统自行交换顺序。
    inline glm::mat4 ComposeWorldTransform(const glm::mat4 &parent_world,
                                           const glm::mat4 &local) noexcept
    {
        return parent_world * local;
    }

    inline glm::mat4 ComposeInstanceTransform(const glm::mat4 &world,
                                              const glm::mat4 &instance_local,
                                              const glm::mat4 &model_local) noexcept
    {
        return world * instance_local * model_local;
    }

    /// 换父节点并保持世界变换：new_parent_world * new_local = old_parent_world * old_local。
    /// 父矩阵退化时返回 false，调用方不得把未定义结果静默当成成功。
    inline bool ReparentPreserveWorld(const glm::mat4 &old_parent_world,
                                      const glm::mat4 &new_parent_world,
                                      const glm::mat4 &old_local,
                                      glm::mat4 &out_new_local) noexcept
    {
        const glm::mat4 old_world = ComposeWorldTransform(old_parent_world, old_local);
        const float det = glm::determinant(glm::mat3(new_parent_world));
        if (!std::isfinite(det) || std::abs(det) < 1e-12f)
            return false;

        out_new_local = glm::inverse(new_parent_world) * old_world;
        return true;
    }

    /// 为保持世界朝向，只要求逆转置旋转部分时使用；平移/缩放不参与方向换算。
    /// 返回值保留原向量长度，调用方按语义决定是否归一化。
    inline glm::vec3 TransformDirectionBetweenSpaces(const glm::mat4 &from_space_to_world,
                                                     const glm::mat4 &to_space_to_world,
                                                     const glm::vec3 &direction_from) noexcept
    {
        const glm::mat3 to_basis(to_space_to_world);
        const float det = glm::determinant(to_basis);
        if (!std::isfinite(det) || std::abs(det) < 1e-12f)
            return glm::vec3(0.0f);

        const glm::vec3 world_dir = TransformDirection(from_space_to_world, direction_from);
        return glm::inverse(to_basis) * world_dir;
    }

    /// 判断线性列是否因非均匀缩放叠加旋转产生剪切（列轴不再正交）。
    /// 镜像（det < 0）本身不算剪切；零长度轴视为退化并返回 true。
    inline bool HasShear(const glm::mat4 &transform, const float epsilon = 1e-4f) noexcept
    {
        const glm::mat3 m(transform);
        const float l0 = glm::length(m[0]);
        const float l1 = glm::length(m[1]);
        const float l2 = glm::length(m[2]);
        if (!(l0 > epsilon) || !(l1 > epsilon) || !(l2 > epsilon))
            return true;

        const glm::vec3 a0 = m[0] / l0;
        const glm::vec3 a1 = m[1] / l1;
        const glm::vec3 a2 = m[2] / l2;
        return std::abs(glm::dot(a0, a1)) > epsilon
            || std::abs(glm::dot(a0, a2)) > epsilon
            || std::abs(glm::dot(a1, a2)) > epsilon;
    }

    /// 粒子出生时的速度继承：发射器平移速度 + 角速度叉乘发射器到粒子的偏移。
    /// offset_world 为粒子相对发射器原点的世界空间偏移。已存活粒子是否跟随发射器由
    /// 各发射器使用模式显式决定，不由本函数改变世界坐标。
    inline glm::vec3 ComputeEmitterPointVelocity(const EmitterMotion &motion,
                                                 const glm::vec3 &offset_world) noexcept
    {
        return motion.linear_velocity + glm::cross(motion.angular_velocity, offset_world);
    }

    inline glm::vec3 ComputeInheritedSpawnVelocity(const EmitterMotion &motion,
                                                    const glm::vec3 &offset_world,
                                                    const glm::vec3 &local_spawn_velocity,
                                                    const float inheritance) noexcept
    {
        const float k = glm::clamp(inheritance, 0.0f, 1.0f);
        return k * ComputeEmitterPointVelocity(motion, offset_world)
             + TransformVelocity(motion.world, local_spawn_velocity);
    }
}//namespace hgl::scene::particle
