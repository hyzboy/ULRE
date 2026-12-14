#pragma once


namespace hgl::scene
{
    struct CopyBufferToImageInfo;
    class BufferManager;
    class EnvironmentManager;
    class Geometry;
    class GeometryManager;
    class RenderPassManager;
    class RenderTargetManager;
    class SamplerManager;
    class ShaderProgramManager;
    class SwapchainModule;
    class GeometryData;
    struct GeometryDataBuffer;
    struct GeometryDrawRange;
    class GeometryVertexFormat;
    class TextureManager;
    class VertexDataManager;
}

// TEMPORARY A-phase namespace bridge (Phase A only).

namespace hgl::graph
{
    struct CameraInfo;
}

namespace hgl::vk
{
    struct VulkanDeviceTestAccess;   // 测试侧友元（只在测试 TU 定义）
    using ::hgl::graph::CameraInfo;
    using ::hgl::scene::CopyBufferToImageInfo;
    using ::hgl::scene::GeometryVertexFormat;
    using ::hgl::scene::TextureManager;
    using ::hgl::scene::VertexDataManager;

    template<typename T> class StructView;
    template<typename T> class ArrayView;
    template<typename T> class IndirectCommandBuffer;
    template<typename DataAccessType> class TypedArrayView;
    template<typename Tag, typename Payload> class ResourceControlStore;
    template<typename Tag, typename Payload> class ResourceRetirementRing;
    template<typename T, int C> class VertexAttribDataAccess;

    class ActiveRowLease;
    class ActiveRowPool;
    class ActiveRowView;
    struct AttachmentTextureCreateInfo;
    class BindlessHandleOwnership;
    class BindlessSlotAllocator;
    class BindlessTextureManager;
    class BufferAddress;
    struct BufferContentRange;
    class BufferContentSource;
    struct BufferLifecycleAccess;
    struct BufferLiveness;
    struct BufferMemoryBarrier2;
    struct BufferObjectRegistryStats;
    class BufferOwner;
    struct BufferPolicy;
    class BufferView;
    class BufferViewAccess;
    class BufferViewProof;
    struct CaptureBufferInfo;
    struct ColorAttachmentTextureCreateInfo;
    struct ColorTextureCreateInfo;
    struct CommandBufferSubmitInfo;
    struct CommandOwner;
    class ComputeCmdBuffer;
    class ComputePipeline;
    struct CreateInstanceLayerInfo;
    class DebugBridgeServer;
    class DebugCaptureQueue;
    class DebugSnapshotGPU;
    class DebugSnapshotQueue;
    class DebugUtils;
    struct DebugUtilsFunction;
    class DebugViewState;
    class DeferredRetirementQueue;
    struct DependencyInfo;
    struct DependencySnapshot;
    struct DepthAttachmentTextureCreateInfo;
    struct DepthStencilAttachmentTextureCreateInfo;
    struct DepthStencilTextureCreateInfo;
    struct DepthTextureCreateInfo;
    class Device;
    class DeviceBuffer;
    struct DeviceBufferData;
    struct DeviceClosePolicy;
    struct DeviceCloseReport;
    class DeviceMemory;
    class DeviceQueue;
    class DeviceQueueCompletionOracle;
    class DeviceRenderPassManage;
    struct DeviceRetireVerdict;
    struct DomainCloseVerdict;
    class Fence;
    struct FinalPipelineKey;
    struct FinalPipelineResolveRequest;
    struct FinalPipelineResolveResult;
    class FrameDebugger;
    struct FrameDiag;
    struct FrameOutputConfig;
    class FrameSubmission;
    struct FrameSubmissionReport;
    class Framebuffer;
    class FramebufferInfo;
    class GpuQueryProfiler;
    struct GpuSubmissionToken;
    class IDeviceCloseContributor;
    class IDeviceCloseHooks;
    class IGPUBuffer;
    class IRenderTarget;
    class ISubmissionProbe;
    class ISubmissionQuerySource;
    struct Image1DArrayCreateInfo;
    struct Image1DCreateInfo;
    struct Image2DArrayCreateInfo;
    struct Image2DCreateInfo;
    struct Image3DCreateInfo;
    struct ImageCreateInfo;
    struct ImageCubeArrayCreateInfo;
    struct ImageCubeCreateInfo;
    struct ImageMemoryBarrier2;
    struct ImageSubresourceRange;
    class ImageView;
    class IndexBuffer;
    class IndirectDispatchBuffer;
    class IndirectDrawBuffer;
    class IndirectMeshTaskBuffer;
    struct InstanceCreateInfo;
    class MappedWindow;
    struct MemoryAllocateInfo;
    struct MemoryBarrier2;
    class MultiQueueCompletionOracle;
    struct ObjectNameBuilder;
    class OffscreenRenderTarget;
    class Pipeline;
    class PipelineResolver;
    struct PipelineShaderStageCreateInfo;
    struct PreferColorSpaces;
    struct PreferFormats;
    struct QueueDomain;
    class QueueSyncGuard;
    class ReBarBuffer;
    class ReadbackRetirementBook;
    class RenderCmdBuffer;
    struct RenderHealthAlert;
    class RenderHealthLedger;
    class RenderPass;
    struct RenderPassOptions;
    struct RenderTargetData;
    class RenderbufferInfo;
    struct RenderingAttachment;
    struct ResourceCloseBlockage;
    struct ResourceLease;
    class ResourceUseEvidence;
    class ResourceUseIndex;
    class ResourceUseIndexAccess;
    class ResourceUseIndexControl;
    class ResourceUseIndexPin;
    class ResourceUseSet;
    struct ResourceUseSetReport;
    struct RetireGateResult;
    class RingLayout;
    struct RingTeardownVerdict;
    class Sampler;
    class Semaphore;
    struct SemaphoreSubmit;
    struct SemaphoreSubmitInfo;
    class ShaderModule;
    class ShaderModuleMap;
    class ShaderProgram;
    class ShaderResource;
    struct ShutdownBlockage;
    class StagedBuffer;
    class SubmissionCompletionOracle;
    class SubmissionEvidence;
    class SubmissionFaults;
    struct SubmissionRecord;
    struct SubmissionRing;
    class SubmissionTracker;
    struct SubmitInfo2;
    struct SubmitReservation;
    struct SubmitResult;
    struct SubpassDescription;
    struct Swapchain;
    struct SwapchainAdvisoryBufferLease;
    struct SwapchainColorTextureCreateInfo;
    struct SwapchainDepthTextureCreateInfo;
    struct SwapchainFrameSync;
    struct SwapchainImage;
    class SwapchainRenderTarget;
    class SwapchainRenderbufferInfo;
    struct SyncContrastDetail;
    struct SyncContrastOptions;
    struct SyncContrastReport;
    struct SyncImageSubresource;
    class SyncObjectLedger;
    struct SyncObjectLedgerStats;
    struct SyncPlanBarrier;
    class SyncPlanBuilder;
    struct SyncPlanFailure;
    struct SyncResourceDesc;
    struct SyncResourceHandle;
    class SyncResourceRegistry;
    struct SyncResourceUse;
    class SyncTrace;
    struct SyncTraceBoundary;
    struct SyncTraceEvent;
    struct SyncTraceFrame;
    class SyncTraceReadLease;
    struct SyncTraceUse;
    struct SyncUseRecord;
    class Texture;
    class Texture1D;
    class Texture1DArray;
    class Texture2D;
    class Texture2DArray;
    class Texture3D;
    struct TextureBatchReadbackItem;
    class TextureCmdBuffer;
    struct TextureCreateInfo;
    class TextureCube;
    class TextureCubeArray;
    struct TextureData;
    class TextureOwner;
    struct TextureReadbackInfo;
    class TrackerCompletionOracle;
    class UploadLaneProvider;
    struct UploadLaneSignal;
    struct UseIndexReport;
    struct UseSetReservation;
    class UseSetSubmitGroup;
    struct UseSetUseEvidence;
    struct VAConfig;
    class VKDebugOut;
    class VertexAttribBuffer;
    struct VertexAttribDataPtr;
    class VertexBufferAllocator;
    struct VertexInputFormat;
    class VulkanCmdBuffer;
    struct VulkanColorSpace;
    struct VulkanDevAttr;
    class VulkanDevAttrAccess;
    class VulkanDevice;
    class VulkanDeviceCreater;
    struct VulkanFormat;
    struct VulkanHardwareRequirement;
    class VulkanInstance;
    class VulkanPhyDevice;
    class VulkanSurface;
}

#include<hgl/vk/VkCompat.h>

namespace hgl::graph
{
    using ::hgl::scene::GeometryVertexFormat;
    using ::hgl::scene::TextureManager;
    using ::hgl::scene::VertexDataManager;
    using namespace ::hgl::vk;
}

namespace hgl::mtl
{
    using ::hgl::scene::GeometryVertexFormat;
    using ::hgl::scene::TextureManager;
    using ::hgl::scene::VertexDataManager;
    using namespace ::hgl::vk;
}

namespace hgl::ecs
{
    using ::hgl::scene::GeometryVertexFormat;
    using ::hgl::scene::TextureManager;
    using ::hgl::scene::VertexDataManager;
    using namespace ::hgl::vk;
}

namespace hgl::app
{
    using ::hgl::scene::GeometryVertexFormat;
    using ::hgl::scene::TextureManager;
    using ::hgl::scene::VertexDataManager;
    using namespace ::hgl::vk;
}

namespace hgl::world
{
    using ::hgl::scene::GeometryVertexFormat;
    using ::hgl::scene::TextureManager;
    using ::hgl::scene::VertexDataManager;
    using namespace ::hgl::vk;
}

namespace hgl::gui
{
    using ::hgl::scene::GeometryVertexFormat;
    using ::hgl::scene::TextureManager;
    using ::hgl::scene::VertexDataManager;
    using namespace ::hgl::vk;
}
