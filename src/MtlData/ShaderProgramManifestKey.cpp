#include <hgl/mtl/ShaderProgramManifestKey.h>

#include <hgl/mtl/DomainEntrySource.h>
#include <hgl/mtl/MaterialTextureProjection.h>
#include <hgl/util/hash/FNV1a.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    uint64 ComputeMaterialProgramManifestKey(
        const ResolvedMaterial &definition,
        const MaterialBuildRequest &request,
        const contract::PhysicalDeviceProfileLite *profile) noexcept
    {
        hgl::hash::FNV1aHasher64 h;

        // 合成材质源身份：由领域契约与配方表面模块决定所用模块源。
        h << definition.domain_name;

        // 着色器**变体**维度（不是配方实例维度）。
        //
        // 这里曾经折进 HashMaterialRecipe（整份实例身份：recipe_name、贴图
        // resource_id、SSBO 行绑定、纯 PSO 状态、回退标记色）。同一个 program_link
        // 因此会分裂成多条 lookup_key：烘焙期只走通其中一条，发行期用另一条查表
        // 必然 miss，现象是「发行版少了某一批材质」。变体键只收真正改变 GLSL 的
        // 字段，判据见 HashMaterialRecipeShaderVariant 的注释。
        const ResolvedMaterialRenderState resolved_state =
            ResolveMaterialRenderState(definition, request.recipe);
        h << HashMaterialRecipeShaderVariant(request.recipe, resolved_state);

        // 图元类型 + 顶点输入 + 编译目标档 + 用途 + ambient provider。
        // 编译目标档里含代码生成代数，跨代际的旧清单自然算出不同的键 ⇒ miss。
        h << HashMaterialProgramBuildContext(
                request.primitive_type,
                request.geometry_vertex_format,
                profile,
                request.shader_program_purpose,
                request.ambient_module_name);
        h << static_cast<uint32>(request.use_meshlet_task_pipeline ? 1u : 0u);

        // 材质源贴图的**投影表示**（2D / cubemap / 八面体展开图）也是变体维度：
        // 它改的是 frag_options 末尾那行 include，即选中的 `SampleMaterialProjected`
        // 实现不同 ⇒ SPIR-V 不同。折进的是**投影枚举**而不是 resource_id ——
        // 指向同一投影的两个不同文件必须共享同一份 SPV（与上面"键不得依赖贴图
        // 绑定"一致：绑定换文件但投影不变时键不动）。
        // 条件与 DomainShaderBuildBackend::BuildDomainOptions 完全一致：只有经
        // material_source_texture 采样的前向无光照材质才会发射那行 include。
        if (!IsDomainDepthPurpose(request.shader_program_purpose)
         && definition.material_source_module_name == "material_source_texture")
        {
            h << static_cast<uint32>(ResolveMaterialSourceProjection(request.recipe));
        }

        // 解析后的渲染模板请求：模板 ID / 版本 / 各槽位模块名与 include 路径。
        //
        // 这才是「实际用了哪份 fragment 源码」的权威描述。此前只靠
        // domain_name + ambient_module_name 间接推导，一旦调用方显式指定了
        // 模板（离线工具、回归夹具、probe）或环境层换了 ambient provider，
        // 两套不同源码就能算出同一个键 ⇒ 发行期取到不匹配的 SPV。
        // 必须吃**已解析**的请求（ResolveBuildRequest 的产物），不是调用方原始输入。
        h << request.render_template_request.GetHash();

        // 请求级顶点节点覆盖（配方里的那份已由 HashMaterialRecipe 覆盖）。
        if (request.has_vertex_node_config_override)
        {
            h << static_cast<uint32>(1)
              << request.vertex_node_config_override;
        }
        else
        {
            h << static_cast<uint32>(0);
        }

        return h;
    }
}//namespace hgl::mtl
