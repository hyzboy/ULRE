#pragma once

#include<hgl/type/String.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VkContractAliases.h>
#include<cstdio>
#include<cstring>

namespace hgl::render::vulkan
{
    class IRenderTarget;
    class Buffer;

    /// 捕获事务错误文本的自有存储：避免保存调用方栈/静态缓冲区裸指针。
    struct CaptureErrorText
    {
        static constexpr uint32_t kCapacity=192;
        char text[kCapacity]{};

        CaptureErrorText()=default;
        CaptureErrorText(const char *value) { Set(value); }
        CaptureErrorText(const CaptureErrorText &)=default;
        CaptureErrorText &operator=(const CaptureErrorText &)=default;

        CaptureErrorText &operator=(const char *value) { Set(value); return *this; }
        CaptureErrorText &operator=(decltype(nullptr)) { text[0]=0; return *this; }

        CaptureErrorText &Set(const char *value)
        {
            if(!value) value="";
            ::snprintf(text,sizeof(text),"%s",value);
            return *this;
        }

        operator const char *() const { return text; }
        const char *c_str() const { return text; }
        explicit operator bool() const { return text[0]!=0; }
        bool IsEmpty() const { return text[0]==0; }
    };

    /// 缓冲注册表对快照模块暴露的身份/能力视图（值拷贝，脱离锁后仍可用）。
    /// owner_world=0 表示设备级全局资源；unavailable_reason 由资源所有者提供，
    /// 队列自身不猜测不可捕获的原因。
    struct CaptureBufferInfo
    {
        bool registered=false;
        bool has_buffer=false;               ///< 绑定了真实 Buffer（旧回读路径要求）
        uint64_t owner_world=0;
        uint64_t generation=0;
        uint64_t size=0;
        BufferUsageFlags usage=BufferUsageFlags{};
        bool transfer_src=false;
        const char *unavailable_reason=nullptr;
        AnsiString name;
    };

    class DebugCaptureQueue
    {
    public:
        enum class Attachment { Color, Depth, ColorDepth, Buffer };
        enum class State { Empty, Queued, Capturing, Succeeded, Failed, Cancelled };
        enum class Source { Swapchain, DebugView, Offscreen, Buffer };

        static constexpr uint32_t kMaxColorAttachments = 8;
        /// 单个捕获组最多成员数 = 全部颜色附件 + 深度附件
        static constexpr uint32_t kMaxGroupMembers = kMaxColorAttachments + 1;
        /// 同时处于捕获事务中的组数量上限（在途组背压）
        static constexpr uint32_t kMaxQueuedGroups = 4;
        /// 单组（含全部成员 + 对齐间隙）的字节硬上限
        static constexpr uint64_t kMaxGroupBytes = 256ull << 20;
        /// 捕获组 manifest 的 schema 版本，桥端与 MCP 端按此版本解析
        static constexpr const char *kGroupSchema = "ulre.capture_group.v1";

        /// 单个附件的可捕获性快照。由目标所有者（渲染目标）在注册/重建时提供，
        /// 队列自身不查询设备，因此可脱离 GPU 单测，且判定基于附件真实属性而非「数量」。
        struct AttachmentInfo
        {
            bool registered=false;             ///<附件是否存在（存在≠可捕获）
            bool transfer_src=false;           ///<usage 含 VK_IMAGE_USAGE_TRANSFER_SRC_BIT
            bool format_supported=false;       ///<宿主能编码/解释该格式
            bool declared=false;               ///<由目标所有者显式登记（true 时不再按旧契约推断）
            VkImage image=nullptr;             ///<当前 VkImage 身份（重建后变化）
            uint64_t image_serial=0;           ///<所有者侧的镜像代次（0=未知）
            VkFormat format=VK_FORMAT_UNDEFINED;
            uint32_t width=0;
            uint32_t height=0;
            uint32_t row_pitch=0;              ///<0=按 width*pixel_size 推算
            VkImageAspectFlags aspect=0;       ///<0=按格式推算
            const char *unavailable_reason=nullptr; ///<不可捕获时的稳定原因串
        };

        /// 捕获事务的帧身份快照（两世界交错时不串帧）。
        struct FrameSource
        {
            uint64_t world_id=0;
            uint64_t frame_serial=0;
            bool valid=false;
        };

        struct CameraSnapshot
        {
            bool valid=false;
            bool ambiguous=false;
            float vp[16]{};
            float inverse_vp[16]{};
            float camera_world_pos[3]{};
            float znear=0;
            float zfar=0;
            uint32_t reversed_z=0;
        };

        struct Result
        {
            struct DeviceIdentity
            {
                bool available=false;
                bool driver_properties_available=false;
                uint32_t vendor_id=0;
                uint32_t device_id=0;
                uint32_t device_type=0;
                uint32_t api_version=0;
                uint32_t driver_version=0;
                uint32_t driver_id=0;
                char device_name[VK_MAX_PHYSICAL_DEVICE_NAME_SIZE]{};
                char driver_name[VK_MAX_DRIVER_NAME_SIZE]{};
                char driver_info[VK_MAX_DRIVER_INFO_SIZE]{};
            };
            struct Secondary
            {
                char path[1024]{};
                char metadata_path[1024]{};
            };
            uint64_t request_id=0;
            uint64_t target_id=0;
            uint64_t frame_id=0;
            uint64_t source_world_id=0;
            uint64_t source_frame_serial=0;
            uint64_t expires_at_ms=0;
            /// 请求建立时冻结的目标代次；与当前代次不一致说明附件已重建。
            uint64_t target_generation=0;
            /// 提交序号：同一目标第几次提交触发了本事务（0=未定）。
            uint64_t submission_serial=0;
            /// ColorDepth/捕获组成员的颜色下标（非颜色附件为 0）。
            uint32_t attachment_index=0;
            /// 本请求是否为捕获组事务（成员清单见 GetGroupResult）。
            bool is_group=false;
            Attachment attachment=Attachment::Color;
            State state=State::Empty;
            Source source=Source::Swapchain;
            uint32_t debug_mode=0;
            bool grouped=false;
            char group_id[192]{};
            uint32_t width=0;
            uint32_t height=0;
            uint32_t pixel_size=0;
            uint32_t row_pitch=0;
            VkFormat format=VK_FORMAT_UNDEFINED;
            uint64_t byte_count=0;
            uint64_t buffer_offset=0;
            BufferUsageFlags buffer_usage=BufferUsageFlags{};
            uint32_t buffer_width=0;
            uint32_t buffer_height=0;
            uint32_t buffer_mip_count=0;
            bool buffer_reversed_z=false;
            uint64_t buffer_generation=0;
            char path[1024]{};
            char metadata_path[1024]{};
            CaptureErrorText error;
            CameraSnapshot camera;
            DeviceIdentity device;
            bool clear_depth_valid=false;
            float clear_depth=0;
            Secondary depth;
        };

        /// 捕获组成员的文件级结果：每个成员一份 raw + 一份 json，全部落地后才发布 manifest。
        struct GroupMember
        {
            uint32_t index=0;                 ///<颜色附件下标（Depth 成员为 0）
            Attachment attachment=Attachment::Color;
            bool published=false;             ///<本成员的两个文件是否已重命名落地
            char path[1024]{};
            char metadata_path[1024]{};
            CaptureErrorText error;           ///<成员级失败原因（自有拷贝）
        };

        struct GroupResult
        {
            uint64_t request_id=0;
            uint64_t target_id=0;
            uint64_t target_generation=0;
            uint64_t frame_id=0;
            uint64_t source_world_id=0;
            uint64_t source_frame_serial=0;
            uint64_t submission_serial=0;
            State state=State::Empty;
            uint32_t member_count=0;
            GroupMember members[kMaxGroupMembers];
            char manifest_path[1024]{};       ///<唯一可发现的发布点
            CaptureErrorText error;
        };

        static uint64_t RegisterTarget(bool color=true,bool depth=true,Source source=Source::Swapchain,
                                       IRenderTarget *bound_target=nullptr,const char *name=nullptr);
        // Registration, processing and unregistration must run on the resource owner/render thread.
        // The owner guarantees that all GPU access is ordered on the graphics queue and that
        // the buffer remains alive and unchanged until ProcessBuffer returns.
        static uint64_t RegisterBuffer(Buffer *buffer,const char *name,
                                       uint32_t buffer_width=0,uint32_t buffer_height=0,
                                       uint32_t buffer_mip_count=0,bool buffer_reversed_z=false,
                                       uint64_t owner_world=0);
        /// 仅登记元数据（无 Buffer）：供非 Buffer 包装的所有者与 CPU 协议
        /// 测试使用。旧 ProcessBuffer 回读路径要求真实缓冲，不受此入口影响。
        static uint64_t RegisterBufferMeta(const char *name,uint64_t size,BufferUsageFlags usage,
                                           uint64_t owner_world=0,const char *unavailable_reason=nullptr);
        /// 所有者更新大小/usage/归属/不可用原因（重建但保留注册时使用）。
        static bool UpdateBufferMeta(uint64_t resource_id,uint64_t size,BufferUsageFlags usage,
                                     uint64_t owner_world,const char *unavailable_reason);
        /// 原地重建：代次自增，冻结旧代次的快照请求按 resource_generation_changed 失败。
        static void BumpBufferGeneration(uint64_t resource_id);
        static bool GetBufferInfo(uint64_t resource_id,CaptureBufferInfo &info);
        /// 快照边界取源：仅当注册仍有效、代次匹配、绑定真实缓冲、具备 TRANSFER_SRC
        /// 且所有者未声明不可用时返回 Buffer*；否则 nullptr。
        /// 调用方（渲染线程）保证返回的缓冲在 GPU 完成证明前保持存活（所有者契约）。
        static Buffer *AcquireSnapshotSource(uint64_t resource_id,uint64_t generation);
        static AnsiString GetBuffersJSON();
        static uint64_t RequestBuffer(uint64_t resource_id,uint64_t offset,uint64_t size,
                                      const char **error=nullptr,uint32_t timeout_ms=30000);
        static void ProcessBuffer(uint64_t resource_id,Buffer *buffer,uint64_t frame_id,
                                  VkQueue submitted_queue,bool submission_succeeded,
                                  uint64_t source_world_id=0,uint64_t source_frame_serial=0);
        static bool SupportsFormat(VkFormat format,Attachment attachment);
        /// 该格式在捕获数据里的每 texel 字节数（与读回实现保持一致），未知返回 0
        static uint32_t FormatPixelSize(VkFormat format,bool color);
        static void SetOffscreenDetails(uint64_t target_id,const VkFormat *colors,uint32_t count,VkFormat depth,
                                        bool can_color,bool can_depth);
        /**
         * 目标所有者登记**逐附件**的可捕获性（批次 D2）。
         *
         * 与 `SetOffscreenDetails` 的区别：不再由「颜色附件数量」推断可用性，而是逐个说明
         * 存在性、TRANSFER_SRC、格式支持、尺寸与镜像身份。任一镜像身份变化即视为重建：
         * 目标代次自增，排队中的请求以 `target_rebuilt` 失败。
         *
         * @param colors      颜色附件信息数组（可为 null）
         * @param color_count `colors` 长度，上限 kMaxColorAttachments
         * @param depth       深度附件信息（可为 null）
         */
        static void SetAttachments(uint64_t target_id,const AttachmentInfo *colors,uint32_t color_count,
                                   const AttachmentInfo *depth);
        /**
         * 多帧目标的槽轮转刷新：当前提交槽的附件纹理与上一槽不同，但目标并未重建。
         * 只替换逐附件描述（格式/尺寸/镜像身份），不递增目标代次，不使已排队请求失败。
         */
        static void UpdateFrameAttachments(uint64_t target_id,const AttachmentInfo *colors,uint32_t color_count,
                                            const AttachmentInfo *depth);
        /// 当前目标代次（0=目标未注册）
        static uint64_t GetTargetGeneration(uint64_t target_id);
        /// 读取已登记的附件信息；`slot` 取 0..kMaxColorAttachments-1 为颜色，末位为深度
        static bool GetAttachmentInfo(uint64_t target_id,uint32_t slot,AttachmentInfo &out);
        static void UnregisterTarget(uint64_t target_id);
        static AnsiString GetTargetsJSON();
        static uint64_t Request(uint64_t target_id,Attachment attachment,const char **error=nullptr,
                                uint32_t timeout_ms=30000);
        /**
         * 请求**同一帧、同一目标**的一组附件（批次 D3）。
         *
         * 请求时即完成全部校验（附件存在性、逐附件可捕获性、成员数、字节预算、在途组数），
         * 校验不过直接返回 0 并给出稳定原因串，绝不留下半成品事务。
         * 成员在捕获时按登记的镜像身份再校验一次，重建则整组失败。
         *
         * @param target_id     目标 id
         * @param color_indices 颜色附件下标数组（可空）
         * @param color_count   下标数量（0 且 want_depth=false 视为空组）
         * @param want_depth    是否包含深度附件
         * @param error         失败原因输出
         * @param timeout_ms    排队超时
         * @return request_id（同时是捕获组 id），0 表示失败
         */
        static uint64_t RequestGroup(uint64_t target_id,const uint32_t *color_indices,uint32_t color_count,
                                     bool want_depth,const char **error=nullptr,uint32_t timeout_ms=30000);
        static bool GetResult(uint64_t request_id,Result &result);
        /// 取捕获组的成员/manifest 结果（非组请求返回 false）
        static bool GetGroupResult(uint64_t request_id,GroupResult &out);
        static bool Cancel(uint64_t request_id);
        static bool Release(uint64_t request_id);
        static bool HasQueued(uint64_t target_id);
        static AnsiString GetResultJSON(uint64_t request_id);
        /// 捕获组 manifest 的 JSON（`ulre.capture_group.v1`）。组未完成时只报状态与原因。
        static AnsiString GetGroupJSON(uint64_t request_id);
        static void BeginFrame(uint64_t target_id,uint64_t frame_id,uint32_t debug_mode=0);
        // 设置当前渲染帧的真实身份（world_id + 全局 frame_serial），供附件捕获盖章。
        static void SetFrameSource(uint64_t world_id,uint64_t frame_serial);
        static void RecordDepthClear(uint64_t target_id,bool full_clear,float value);
        static void RecordCamera(uint64_t target_id,const ::hgl::graph::CameraInfo *camera);
        static bool CopyCamera(uint64_t from_target,uint64_t to_target,uint64_t frame_id);
        static void Process(IRenderTarget *target,uint64_t target_id,uint64_t frame_id);
        static void FailQueued(uint64_t target_id,const char *error,const char *detail=nullptr);
        static void ResetAllTargets();
    };
}

#include<hgl/render/vulkan/VkFwd.h>
