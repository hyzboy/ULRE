#pragma once

#include<hgl/scene/particle/ParticleAttributeContract.h>
#include<hgl/scene/particle/ParticleStageContract.h>
#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VkFwd.h>
#include<hgl/render/vulkan/VKSubmissionToken.h>

namespace hgl::scene
{
    class GraphicsContext;
    class ShaderProgramManager;
}

namespace hgl::scene::particle
{
    /// 与 ShaderLibrary/compute/particle_*.glsl 的 control buffer 同构（32B）。
    struct alignas(16) ParticleSimulationControl
    {
        uint32_t active_count = 0u;      ///< 活跃粒子数（紧凑存储于 state A 前 N 行）
        uint32_t spawn_base = 0u;        ///< 本步出生写入的起点槽
        uint32_t reserved_count = 0u;    ///< Spawn pass 原子预留偏移，Compact 末清零
        uint32_t overflow_count = 0u;    ///< 累计因容量不足丢弃的出生数
        uint32_t dead_count = 0u;        ///< 上一步死亡数
        uint32_t last_alive_count = 0u;  ///< 上一步 Compact 后的存活数
        uint32_t invalid_count = 0u;     ///< 累计检测到的 NaN/Inf 粒子数（诊断）
        uint32_t _pad = 0u;
    };
    static_assert(sizeof(ParticleSimulationControl) == 32u,
                  "ParticleSimulationControl GPU ABI must be 32 bytes");

    /// GPU compute push constant（64B）。CPU 与三个 compute shader 使用同一布局。
    struct alignas(8) ParticleSimulationPush
    {
        uint64_t state_a_addr = 0u;
        uint64_t state_b_addr = 0u;
        uint64_t control_addr = 0u;
        uint64_t indirect_addr = 0u;
        uint64_t module_addr = 0u;
        uint32_t capacity = 0u;
        uint32_t spawn_count = 0u;
        uint32_t spawn_step_id = 0u;
        uint32_t module_count = 0u;
        uint32_t groups_x = 1u;
        float dt = 0.0f;
    };
    static_assert(sizeof(ParticleSimulationPush) == 64u,
                  "ParticleSimulationPush GPU ABI must be 64 bytes");

    /// 确定性随机数（整数哈希）；CPU 与 GLSL 使用同一公式，不依赖平台三角函数。
    inline uint32_t ParticleSpawnHash(const uint32_t id, const uint32_t salt) noexcept
    {
        uint32_t h = id * 747796405u + 2891336453u + salt * 374761393u;
        h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
        h = (h >> 22u) ^ h;
        return h;
    }

    inline float ParticleSpawnRand(const uint32_t id, const uint32_t salt) noexcept
    {
        return static_cast<float>(ParticleSpawnHash(id, salt) & 0x00FFFFFFu) * (1.0f / 16777216.0f);
    }

    /// 出生默认值。stable_id 由 spawn_step_id/capacity/spawn_index 唯一决定；
    /// 同一 spawn 步的每个粒子随机数与位置不依赖 GPU 线程调度顺序。
    inline ParticleState MakeDefaultSpawnParticle(const uint32_t spawn_step_id,
                                                   const uint32_t spawn_index,
                                                   const uint32_t capacity) noexcept
    {
        ParticleState s;
        const uint32_t id = spawn_step_id * capacity + spawn_index + 1u;
        s.stable_id = id;
        s.seed = ParticleSpawnRand(id, 9u);

        s.position[0] = (ParticleSpawnRand(id, 0u) - 0.5f) * 4.0f;
        s.position[1] = (ParticleSpawnRand(id, 1u) - 0.5f) * 4.0f;
        s.position[2] = 1.0f + ParticleSpawnRand(id, 2u) * 2.0f;

        s.velocity[0] = (ParticleSpawnRand(id, 3u) - 0.5f) * 1.5f;
        s.velocity[1] = (ParticleSpawnRand(id, 4u) - 0.5f) * 1.5f;
        s.velocity[2] = 0.25f + ParticleSpawnRand(id, 5u) * 1.5f;

        s.age = 0.0f;
        s.lifetime = 2.0f + ParticleSpawnRand(id, 6u) * 3.0f;
        s.pixel_size[0] = 16.0f + ParticleSpawnRand(id, 7u) * 24.0f;
        s.pixel_size[1] = 16.0f + ParticleSpawnRand(id, 8u) * 24.0f;
        s.texture_layer = id % 4u;
        s.color[0] = 0.35f + ParticleSpawnRand(id, 10u) * 0.65f;
        s.color[1] = 0.35f + ParticleSpawnRand(id, 11u) * 0.65f;
        s.color[2] = 0.35f + ParticleSpawnRand(id, 12u) * 0.65f;
        s.color[3] = 1.0f;
        s.rotation[0] = 0.0f; s.rotation[1] = 0.0f;
        s.rotation[2] = 0.0f; s.rotation[3] = 1.0f;
        s.angular_velocity[0] = (ParticleSpawnRand(id, 13u) - 0.5f) * 0.5f;
        s.angular_velocity[1] = (ParticleSpawnRand(id, 14u) - 0.5f) * 0.5f;
        s.angular_velocity[2] = (ParticleSpawnRand(id, 15u) - 0.5f) * 2.0f;
        s.state_flags = static_cast<uint32_t>(ParticleStateFlag::Alive)
                      | static_cast<uint32_t>(ParticleStateFlag::JustSpawned);
        return s;
    }

    /// 当前 GPU compute 实现支持的模块种类；未支持的种类必须拒绝执行，不得静默跳过。
    inline bool IsSupportedParticleComputeKind(const ParticleModuleKind kind) noexcept
    {
        switch (kind)
        {
        case ParticleModuleKind::Gravity:
        case ParticleModuleKind::Wind:
        case ParticleModuleKind::PointAttractor:
        case ParticleModuleKind::Drag:
        case ParticleModuleKind::Vortex:
        case ParticleModuleKind::CurlNoise:
        case ParticleModuleKind::VelocityClamp:
        case ParticleModuleKind::IntegrateMotion:
        case ParticleModuleKind::AgeCurves:
            return true;
        default:
            return false;
        }
    }

    inline bool ValidateComputeParticlePlan(const ParticleModulePlan &plan,
                                            uint32_t &out_unsupported_index) noexcept
    {
        out_unsupported_index = UINT32_MAX;
        const ParticleModuleValidation validation = ValidateParticleModulePlan(plan);
        if (!validation.valid)
        {
            out_unsupported_index = validation.offending_index;
            return false;
        }
        for (uint32_t i = 0u; i < plan.GetCount(); ++i)
        {
            const ParticleModuleDesc &m = plan.modules.GetData()[i];
            if (m.stage == ParticleModuleStage::ParticleUpdate
             && !IsSupportedParticleComputeKind(m.kind))
            {
                out_unsupported_index = i;
                return false;
            }
        }
        return true;
    }

    /// CPU 参考模拟器：与 GPU 实现使用同一出生随机数、模块语义和 Compact 顺序。
    /// 只用于数值对拍；正式路径不逐实例调用本类。
    class ParticleSimulationCPU
    {
        uint32_t capacity_ = 0u;
        ValueArray<ParticleState> states_;
        ParticleSimulationControl control_{};

    public:
        bool Initialize(const uint32_t capacity);
        bool Step(const float dt, const uint32_t spawn_count, const uint32_t spawn_step_id,
                  const ParticleModulePlan &plan);

        uint32_t GetCapacity() const { return capacity_; }
        const ParticleSimulationControl &GetControl() const { return control_; }
        uint32_t GetActiveCount() const { return control_.active_count; }
        const ParticleState *GetStates() const { return states_.GetData(); }
    };

    /// GPU compute 粒子模拟执行器。状态常驻 GPU（state A/B/control/indirect），
    /// 每步依次 Spawn → Update → Compact；CPU 仅上传模块计划与读取诊断快照。
    /// 计算使用独立 compute queue 并在 Step 末等待 fence，保证读回/下一步安全。
    class GPUParticleSimulation final
    {
        scene::GraphicsContext *graphics_ = nullptr;
        ::hgl::render::vulkan::Device *device_ = nullptr;
        scene::ShaderProgramManager *shader_manager_ = nullptr;
        ::hgl::render::vulkan::ComputeCmdBuffer *compute_cmd_ = nullptr;
        ::hgl::render::vulkan::Queue *compute_queue_ = nullptr;

        ::hgl::render::vulkan::Buffer *state_a_ = nullptr;
        ::hgl::render::vulkan::Buffer *state_b_ = nullptr;
        ::hgl::render::vulkan::Buffer *control_ = nullptr;
        ::hgl::render::vulkan::Buffer *indirect_ = nullptr;
        ::hgl::render::vulkan::Buffer *modules_ = nullptr;

        ::hgl::render::vulkan::ComputePipeline *spawn_pipeline_ = nullptr;
        ::hgl::render::vulkan::ComputePipeline *update_pipeline_ = nullptr;
        ::hgl::render::vulkan::ComputePipeline *compact_pipeline_ = nullptr;

        uint32_t capacity_ = 0u;
        uint32_t groups_x_ = 1u;
        uint32_t module_capacity_ = 32u;
        bool initialized_ = false;
        ::hgl::render::vulkan::GpuSubmissionToken last_token_{};

    public:
        GPUParticleSimulation() = default;
        GPUParticleSimulation(const GPUParticleSimulation &) = delete;
        GPUParticleSimulation &operator=(const GPUParticleSimulation &) = delete;
        ~GPUParticleSimulation();

        bool Initialize(scene::GraphicsContext *graphics, const uint32_t capacity,
                        const uint32_t groups_x = 1u);
        void Shutdown();
        bool IsInitialized() const { return initialized_; }

        /// 记录并提交一步 GPU 计算，等待本步 fence；不自动读回状态。
        bool Step(const float dt, const uint32_t spawn_count, const uint32_t spawn_step_id,
                  const ParticleModulePlan &plan);

        /// 读取最近一步的控制统计与当前活跃粒子（前 active_count 行，按 Compact 顺序）。
        bool Readback(ValueArray<ParticleState> &out_states,
                      ParticleSimulationControl &out_control) const;
        /// 读取 GPU 生成的间接绘制参数 {groups_x, alive_count, 1}。
        bool ReadbackIndirect(uint32_t out_args[3]) const;

        /// 渲染消费者只读视图（不转移所有权）。ParticleQuad 直连要求 groups_x == 1：
        /// 间接命令解释为 {groupCountX=1, groupCountY=alive, groupCountZ=1}。
        ::hgl::render::vulkan::Device *GetRenderDevice() const { return device_; }
        ::hgl::render::vulkan::Buffer *GetRenderStateBuffer() const { return state_a_; }
        ::hgl::render::vulkan::Buffer *GetRenderIndirectBuffer() const { return indirect_; }
        uint32_t GetRenderCapacity() const { return capacity_; }
        uint32_t GetRenderGroupsX() const { return groups_x_; }

        /// 消费者必须在 Shutdown 前解绑；Step 已用同一图形队列的 compute 提交并等待 fence。
        /// 生产不保证跨队列族所有权转移；构造队列与渲染共享设备图形队列。
    };
}
