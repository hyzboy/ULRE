#pragma once

#include<hgl/mtl/MtlIncludes.h>
#include <hgl/render/vulkan/VkFwd.h>

/**
 * LifecycleTestAccess —— 关闭仲裁动作的**测试专用**访问器。
 *
 * 为什么需要它：`Clear()` 是整表关闭动作，必须是宿主关闭仲裁的专属职责。
 * 它在生产头文件里已被收为 `private`（业务层不可见），测试又需要在同一进程内
 * 验证「清表 → 身份失效 → 载荷分流」的语义，因此用仓库既有的
 * `friend struct XxxTestAccess` 模式开一个**只在测试目标里定义**的入口。
 *
 * 约束：
 *   · 本头文件只允许 `src/ecs/tests/` 包含；
 *   · 每个结构体必须与头文件里的 friend 声明同名同命名空间；
 *   · 不新增任何公开生产 API —— 访问器就是测试侧的最后一层。
 */

#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include <hgl/scene/vulkan/assets/EnvironmentAssetRegistry.h>
#include <hgl/scene/vulkan/assets/MaterialDataBlockRegistry.h>
#include <hgl/ecs/support/render/GeometryBindingAdapter.h>
#include <hgl/scene/vulkan/assets/ModelAsset.h>
#include <hgl/scene/font/FontSourceRegistry.h>
#include <hgl/scene/module/TextureManager.h>

namespace hgl::scene
{
    struct GeometryAssetRegistryTestAccess
    {
        static void Clear(GeometryAssetRegistry &registry) { registry.Clear(); }

        /// 验证「闸门开启后保活项由注册表统一销毁」的推进点。
        static void PumpRetained(GeometryAssetRegistry &registry) { registry.PumpRetainedGeometry(); }

        /// G-3：表外已构造好的载荷入表（生产零调用；收为 private 后仅测试可达）。
        static bool RegisterOwned(GeometryAssetRegistry &registry, GeometryAsset *asset)
        {
            return registry.RegisterOwnedAsset(asset);
        }
    };

    struct PrimitiveAssetRegistryTestAccess
    {
        static void Clear(PrimitiveAssetRegistry &registry) { registry.Clear(); }

        /// 测试专用：入表一条默认图元载荷，取得真实代际句柄（生产零调用）。
        static PrimitiveHandle RegisterDefault(PrimitiveAssetRegistry &registry)
        {
            PrimitiveAssetRegistry::Entry *entry = new PrimitiveAssetRegistry::Entry;
            entry->resource_id = U8_TEXT("binding_adapter_test");
            if (!registry.RegisterEntry(entry))
            {
                delete entry;
                return PrimitiveHandle();
            }
            return entry->handle;
        }
    };

    struct EnvironmentAssetRegistryTestAccess
    {
        static bool Clear(EnvironmentAssetRegistry &registry) { return registry.Clear(); }
    };

    struct ModelAssetRegistryTestAccess
    {
        static void Clear(ModelAssetRegistry &registry) { registry.Clear(); }

        /// G-3：表外已构造好的载荷入表（生产零调用；收为 private 后仅测试可达）。
        static bool RegisterOwned(ModelAssetRegistry &registry, ModelAsset *asset)
        {
            return registry.RegisterOwnedAsset(asset);
        }
    };

    struct TextureManagerTestAccess
    {
        /// 仅供测试的物理销毁入口；生产路径必须走句柄退休 / 份额归还 / 关闭仲裁。
        static void Destroy(TextureManager &manager, ::hgl::render::vulkan::Texture *tex) { manager.Destory(tex); }
    };

    struct FontSourceRegistryTestAccess
    {
        /// 整表关闭是宿主关闭仲裁的职责；测试需要验证「借用阻塞 → 计数 → 归还后收敛」。
        static bool Clear(FontSourceRegistry &registry) { return registry.Clear(); }

        static void SetSlotFaultInjection(FontSourceRegistry &registry,
                                          const bool acquire_failure,
                                          const bool free_reserve_failure)
        {
            registry.slots.SetFaultInjectionForTesting(acquire_failure,
                                                        free_reserve_failure, false);
        }

        static void FailNextEntryRegistration(FontSourceRegistry &registry)
        {
            registry.fail_next_entry_registration_for_testing = true;
        }
    };
}//namespace hgl::scene

namespace hgl::ecs
{
    struct GeometryBindingAdapterTestAccess
    {
        static void SetRegistry(GeometryBindingAdapter &adapter,
                                ::hgl::scene::PrimitiveAssetRegistry *registry)
        {
            adapter.test_registry = registry;
        }
    };
}//namespace hgl::ecs

namespace hgl::mtl
{
    struct MaterialDataBlockRegistryTestAccess
    {
        static bool Clear(MaterialDataBlockRegistry &registry) { return registry.Clear(); }
    };
}//namespace hgl::mtl
