#pragma once

#include<hgl/scene/impostor/ImpostorAsset.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>

namespace hgl::scene
{
    class GraphicsContext;
}

namespace hgl::scene::impostor
{
    enum class ImpostorAssetLoadState : uint8_t
    {
        Idle = 0,
        Loading,
        Ready,
        Failed,
        Cancelled,
    };

    const char *GetImpostorAssetLoadStateName(ImpostorAssetLoadState state) noexcept;

    /// 预烘焙 Impostor 发布资产装载器。
    ///
    /// 1. 经受管资产索引读取并验证 `.imp.fb` 元数据；
    /// 2. 校验每个必需通道的发布态 TextureArray 契约（数组身份证、尺寸/格式/mip、
    ///    逐层 GUID 顺序）后为每个通道取得受管 TextureAsset 句柄（由
    ///    TextureStreamingSystem 驱动异步读盘/上传）；
    /// 3. Update() 仅在全部通道纹理数组整组 Ready 且契约一致时事务性生成
    ///    ImpostorSnapshot；任一通道失败/迟到完成/取消/重启都不会发布半成品。
    /// 快照借用受管纹理数组，不销毁底层纹理；资源归 TextureManager/TextureAsset 表所有。
    class ImpostorAssetLoader final
    {
    public:
        explicit ImpostorAssetLoader(GraphicsContext *graphics);
        ~ImpostorAssetLoader();

        ImpostorAssetLoader(const ImpostorAssetLoader &) = delete;
        ImpostorAssetLoader &operator=(const ImpostorAssetLoader &) = delete;

        /// 开始（或替换）一次加载；要求发布态资产 URI 经 pack 挂载
        /// （如 `imp:pack(res):impostor/FlightHelmet`）。
        bool Start(const AnsiString &asset_uri);

        /// 取消在途加载：忽略所有迟到完成，不发布快照；可随后重新 Start。
        void Cancel();

        /// 取消并释放当前快照引用（析构自动调用）；不销毁管理器拥有的纹理资源。
        void Shutdown();

        /// 轮询受管纹理数组状态并尝试事务性发布；不驱动流送系统本身。
        ImpostorAssetLoadState Update();

        ImpostorAssetLoadState GetState() const;
        ImpostorStatusReason GetReason() const;
        const AnsiString &GetError() const;
        uint32_t GetReadyChannelCount() const;
        uint32_t GetRequiredChannelCount() const;
        const ImpostorBakedData &GetAssetData() const;

        /// 仅 Ready 时返回发布的快照；取消/失败/加载中返回空。
        SharedPtr<ImpostorSnapshot> GetSnapshot() const;

    private:
        struct Impl;
        mutable AutoDelete<Impl> impl_;
    };
}
