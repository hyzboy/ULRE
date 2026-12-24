#include<hgl/log/LogModules.h>
#include<hgl/ShaderCompilerAPI.h>
#include"TBuiltInResourceCompat.h"
#include<hgl/platform/ExternalModule.h>
#include<hgl/sync/Mutex.h>
#include<hgl/type/StringList.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Path.h>
#include<hgl/log/Logger.h>
#include<hgl/render/contracts/DescriptorSetTypeDef.h>
#include<hgl/mtl/contract/ShaderGenProfileTargetVersion.h>
#include<hgl/mtl/contract/ShaderGenPhysicalDeviceProfileJson.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include<hgl/mtl/ShaderCompilerProfileAPI.h>
#include "ShaderReflectionData.h"
#include "SPVParseFlat.h"

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl
{
    namespace render
    {
        enum class ShaderLanguageType
        {
            GLSL=0,
            HLSL,

            MAX=0xff
        };//enum class ShaderType

        struct CompileInfo
        {
            ShaderLanguageType  shader_type     = ShaderLanguageType::GLSL;
            const char *        entrypoint      = nullptr;                      //it only used in HLSL

            uint32_t            includes_count  = 0;
            const char **       includes        = nullptr;

            const char *        preamble        = nullptr;

            uint32_t            vulkan_version  = ::hgl::mtl::contract::TARGET_VULKAN_VERSION;
            uint32_t            spv_version     = ::hgl::mtl::contract::TARGET_SPV_VERSION;
            // ABI 2 ignores this trailing field; ABI 3 reads it. Keep the
            // plugin's opt-in -O default (off) so frozen SPIR-V baselines stay
            // reproducible across the 9eb71b7 -> 7b8c833 interface transition.
            uint32_t            optimize        = 0;
        };

        static ::hgl::mtl::contract::PhysicalDeviceProfileLite g_pd_profile{};
        static bool g_pd_profile_valid = false;

        static CompileInfo compile_info;

        /// include 根表。主着色器的固定 include 表 + 构建期生成的 options 需要同时可见，
        /// 故支持多于一个根；数量极小（主根 + 至多几个 per-program 目录），用定长表，
        /// 不为它引入动态容器。
        static constexpr uint32_t MAX_INCLUDE_ROOTS = 2;   // 插件契约：includes[0]=库根，includes[1]=generated 根，多于此插件直接拒绝

        static OSString     g_include_root;                            // roots[0]（主根）
        static AnsiString   g_include_utf8[MAX_INCLUDE_ROOTS];         // 全部根的 UTF-8 文本（所有权）
        static const char * g_include_ptrs[MAX_INCLUDE_ROOTS] = {};    // 指向 g_include_utf8 的稳定视图
        static uint32_t     g_include_root_count = 0;

        struct SPVParseData;

        struct GLSLCompilerInterface
        {
            // 接口 ABI 版本：TBuiltInResourceCompat 按 sizeof 跨插件边界传递
            // （本文件 :77/:128 ↔ 插件 glsl2spv.cpp GetLimit/SetLimit 的 size 校验），
            // glslang 升版改 TBuiltInResource 布局时两端必须同步 bump，
            // 否则 limits 静默 no-op。插件侧填常量，加载后校验。
            uint32_t    abi_version;

            bool        (*Init)();
            void        (*Close)();

            bool        (*GetLimit)(void *,const int);
            bool        (*SetLimit)(void *,const int);

            uint32_t    (*GetType)(const char *ext_name);
            SPVData *   (*Compile)(const uint32_t stage,const char *shader_source, const CompileInfo *ci);
            SPVData *   (*CompileFromPath)(const uint32_t stage,const char *shader_filename, const CompileInfo *ci);

            void        (*Free)(SPVData *);

            SPVParseData *(*ParseSPV)(SPVData *spv_data);
            void        (*FreeParseSPVData)(SPVParseData *);

            // These tail callbacks already exist in plugin ABI v2; the host
            // previously declared only the interface prefix.
            uint8_t *    (*CreateShaderFlat)(
                uint32_t shader_stage,
                const char *entrypoint,
                const SPVData *spv_data,
                const SPVParseData *parsed,
                uint32_t *out_size);
            void         (*FreeShaderFlat)(uint8_t *flat_data);
        };

        static GLSLCompilerInterface *gsi=nullptr;

        static int ClampU64ToInt(const uint64_t value)
        {
            return value > 0x7fffffffull ? 0x7fffffff : static_cast<int>(value);
        }

        static void ApplyPhysicalDeviceProfileToCompilerLimits(const ::hgl::mtl::contract::PhysicalDeviceProfileLite &profile)
        {
            if(!gsi || !gsi->GetLimit || !gsi->SetLimit)
                return;

            TBuiltInResourceCompat bir{};
            if(!gsi->GetLimit(&bir, sizeof(TBuiltInResourceCompat)))
                return;

            if(profile.limits.max_vertex_input_attributes>0)
            {
                const int attribs=static_cast<int>(profile.limits.max_vertex_input_attributes);

                bir.maxVertexAttribs=attribs;
                bir.maxVertexOutputVectors=attribs;
                bir.maxVaryingVectors=(attribs>=8)?8:attribs;

                const int components=attribs*4;
                bir.maxVertexOutputComponents=components;
                bir.maxFragmentInputComponents=components;
            }

            if(profile.limits.max_uniform_buffer_range>0)
            {
                const int uniform_components=ClampU64ToInt(profile.limits.max_uniform_buffer_range/16ull);
                bir.maxVertexUniformComponents=uniform_components;
                bir.maxFragmentUniformComponents=uniform_components;
                bir.maxComputeUniformComponents=uniform_components;
                bir.maxGeometryUniformComponents=uniform_components;
                bir.maxTessControlUniformComponents=uniform_components;
                bir.maxTessEvaluationUniformComponents=uniform_components;
            }

            if(profile.limits.max_storage_buffer_range>0)
            {
                bir.maxAtomicCounterBufferSize=ClampU64ToInt(profile.limits.max_storage_buffer_range);
            }

            if(profile.limits.max_bound_descriptor_sets>0)
            {
                const int sets=static_cast<int>(profile.limits.max_bound_descriptor_sets);
                bir.maxCombinedTextureImageUnits=sets*8;
                bir.maxCombinedImageUnitsAndFragmentOutputs=sets*4;
                bir.maxCombinedShaderOutputResources=sets*4;

                // 描述符集终态 2 集（Scene/Bindless 全局）——Vulkan 规范
                // maxBoundDescriptorSets 下限 4 恒满足，无需门槛检查（DESCRIPTOR_SET_TYPE_COUNT=2）。
            }

            bir.maxGeometryOutputVertices = profile.features.geometry_shader ? bir.maxGeometryOutputVertices : 0;
            bir.maxTessPatchComponents = profile.features.tessellation_shader ? bir.maxTessPatchComponents : 0;
            bir.maxTessGenLevel = profile.features.tessellation_shader ? bir.maxTessGenLevel : 0;

            // VK_EXT_mesh_shader limits（从物理设备实际查询，替代插件硬编码默认值）
            if(profile.limits.max_mesh_work_group_size_x>0)
            {
                bir.maxMeshWorkGroupSizeX_EXT   = static_cast<int>(profile.limits.max_mesh_work_group_size_x);
                bir.maxMeshWorkGroupSizeY_EXT   = static_cast<int>(profile.limits.max_mesh_work_group_size_y);
                bir.maxMeshWorkGroupSizeZ_EXT   = static_cast<int>(profile.limits.max_mesh_work_group_size_z);
                bir.maxTaskWorkGroupSizeX_EXT   = static_cast<int>(profile.limits.max_task_work_group_size_x);
                bir.maxTaskWorkGroupSizeY_EXT   = static_cast<int>(profile.limits.max_task_work_group_size_y);
                bir.maxTaskWorkGroupSizeZ_EXT   = static_cast<int>(profile.limits.max_task_work_group_size_z);
                bir.maxMeshOutputVerticesEXT    = static_cast<int>(profile.limits.max_mesh_output_vertices);
                bir.maxMeshOutputPrimitivesEXT  = static_cast<int>(profile.limits.max_mesh_output_primitives);
                bir.maxMeshViewCountEXT         = static_cast<int>(profile.limits.max_mesh_view_count);
            }

            // Vulkan 1.4 核心：descriptor indexing 无条件可用（vulkan1.4.md 第 1 项）
            bir.limits.generalUniformIndexing = true;
            bir.limits.generalSamplerIndexing = true;
            bir.limits.generalVariableIndexing = true;

            gsi->SetLimit(&bir, sizeof(TBuiltInResourceCompat));
        }

        static void ApplyShaderCompilerPhysicalDeviceProfile(const ::hgl::mtl::contract::PhysicalDeviceProfileLite &profile)
        {
            g_pd_profile = profile;
            g_pd_profile_valid = true;

            compile_info.vulkan_version = ::hgl::mtl::contract::TARGET_VULKAN_VERSION;
            compile_info.spv_version = ::hgl::mtl::contract::TARGET_SPV_VERSION;

            MLogInfoF(ShaderCompiler,"[GLSLCompiler] target vulkan={}.{} spv={}.{}",
                     ::hgl::mtl::contract::VulkanVersionMajor(compile_info.vulkan_version),
                     ::hgl::mtl::contract::VulkanVersionMinor(compile_info.vulkan_version),
                     (compile_info.spv_version >> 16) & 0xff,
                     (compile_info.spv_version >> 8) & 0xff);

            ApplyPhysicalDeviceProfileToCompilerLimits(g_pd_profile);
        }

        }//namespace render

        namespace mtl
        {
        void SetShaderCompilerPhysicalDeviceProfile(const ::hgl::mtl::contract::PhysicalDeviceProfileLite &profile)
        {
            ::hgl::render::ApplyShaderCompilerPhysicalDeviceProfile(profile);
        }

        bool SetShaderCompilerPhysicalDeviceProfileFromJson(const char *json_text)
        {
            if(!json_text)
                return false;

            ::hgl::mtl::contract::PhysicalDeviceProfileLite profile;
            if(!::hgl::mtl::contract::BuildPhysicalDeviceProfileFromCollectorJson(json_text,profile))
                return false;

            SetShaderCompilerPhysicalDeviceProfile(profile);
            return true;
        }

        }//namespace mtl

        namespace render
        {

        static ExternalModule *gsi_module=nullptr;

        typedef GLSLCompilerInterface *(*GetInterfaceFUNC)();

        // 与插件侧 glsl2spv.cpp 的 plug_in_interface 首字段同步。
        // ABI 2 = pinned 9eb71b7; ABI 3 = opt-in -O field appended in 7b8c833.
        // Both layouts share the leading fields, and CompileInfo only appends optimize.
        constexpr uint32_t kGLSLCompilerInterfaceMinABIVersion = 2;
        constexpr uint32_t kGLSLCompilerInterfaceMaxABIVersion = 3;

        bool InitShaderCompiler()
        {
            if(gsi)return(true);

            OSString cur_path;
            OSString glsl_compiler_fullname;

            if(!filesystem::GetCurrentPath(cur_path))
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Init failed: cannot get current path");
                return(false);
            }
            glsl_compiler_fullname=filesystem::JoinPathWithFilename(cur_path,OS_TEXT("GLSLCompiler") HGL_PLUGIN_EXTNAME);

            gsi_module=LoadExternalModule(glsl_compiler_fullname);

            if(!gsi_module)
            {
                // fallback: 可执行文件目录（构建输出目录）——cwd 拼接仅覆盖
                // 从仓库根运行的情况；exe 目录才是 dll 的常规位置
#ifdef _WIN32
                wchar_t module_path[MAX_PATH + 1] = {};
                const DWORD module_path_len =
                    GetModuleFileNameW(nullptr, module_path, MAX_PATH);
                if (module_path_len > 0)
                {
                    const OSString exe_path(module_path);
                    const int slash =
                        exe_path.FindRightChar(HGL_DIRECTORY_SEPARATOR);
                    if (slash >= 0)
                    {
                        glsl_compiler_fullname =
                            filesystem::JoinPathWithFilename(
                                exe_path.GetSubString(0, slash),
                                OS_TEXT("GLSLCompiler") HGL_PLUGIN_EXTNAME);
                        gsi_module = LoadExternalModule(glsl_compiler_fullname);
                    }
                }
#endif
            }

            if(!gsi_module)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Init failed: cannot load GLSLCompiler plugin module");
                return(false);
            }

            GetInterfaceFUNC get_func;

            get_func=GetInterfaceFUNC(gsi_module->GetFunc("GetInterface"));

            if(get_func)
            {
                gsi=get_func();
                if(gsi)
                {
                    if (gsi->abi_version < kGLSLCompilerInterfaceMinABIVersion
                        || gsi->abi_version > kGLSLCompilerInterfaceMaxABIVersion)
                    {
                        MLogErrorF(ShaderCompiler,"[GLSLCompiler] interface ABI mismatch: plugin={} supported={}..{}; rebuild the plugin for the current include/resource contract",
                                  gsi->abi_version, kGLSLCompilerInterfaceMinABIVersion, kGLSLCompilerInterfaceMaxABIVersion);
                        gsi=nullptr;
                        CloseShaderCompiler();
                        return false;
                    }

                    if(gsi->Init())
                    {
                        if(g_pd_profile_valid)
                            ApplyPhysicalDeviceProfileToCompilerLimits(g_pd_profile);

                        if (::hgl::mtl::GetShaderIncludeRoot().IsEmpty())
                        {
                            CloseShaderCompiler();
                            return false;
                        }

                        // 插件就绪。运行时构建后端由消费方显式安装
                        // （AppFramework / 门禁 / 工具各自调用
                        //  ::hgl::mtl::InstallDomainShaderBuildBackend()，
                        //  见 src/MtlShaderBuild/compile/ShaderProgramBuildBackendInstall.h）。
                        return(true);
                    }

                    MLogErrorF(ShaderCompiler,"[GLSLCompiler] Init failed: plugin interface init returned false");
                }
                else
                {
                    MLogErrorF(ShaderCompiler,"[GLSLCompiler] Init failed: GetInterface returned null");
                }
            }
            else
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Init failed: cannot resolve GetInterface symbol");
            }

            gsi=nullptr;
            delete gsi_module;
            gsi_module=nullptr;
            return(false);
        }

        void CloseShaderCompiler()
        {
            g_include_root.Clear();
            for (uint32_t i = 0; i < MAX_INCLUDE_ROOTS; ++i)
            {
                g_include_utf8[i].Clear();
                g_include_ptrs[i] = nullptr;
            }
            g_include_root_count = 0;
            compile_info.includes = nullptr;
            compile_info.includes_count = 0;

            if(gsi)
            {
                gsi->Close();
                gsi=nullptr;
            }

            if(gsi_module)
            {
                delete gsi_module;
                gsi_module=nullptr;
            }
        }

        }//namespace render

        namespace mtl
        {
        // 单个根：归一化为绝对路径并校验存在。
        static bool ResolveIncludeRootPath(const char *path, OSString &out_root)
        {
            OSString root = filesystem::NormalizeFilename(ToOSString(path ? path : ""));
            if (!root.IsEmpty()
             && root[0] != HGL_DIRECTORY_SEPARATOR
             && (root.Length() < 2 || root[1] != ':'))
            {
                OSString current;
                if (!filesystem::GetCurrentPath(current))
                {
                    MLogErrorF(ShaderCompiler,"[GLSLCompiler] Cannot resolve include root");
                    return false;
                }
                root = filesystem::NormalizeFilename(
                    (filesystem::Path(current) / root).ToOSString());
            }
            if (root.IsEmpty() || !filesystem::IsDirectory(root))
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Include root must be an existing directory");
                return false;
            }

            out_root = root;
            return true;
        }

        bool SetShaderIncludeRoots(const char **paths, const uint32_t count)
        {
            if (!paths || count == 0)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Include root list is empty");
                return false;
            }

            if (count > ::hgl::render::MAX_INCLUDE_ROOTS)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Too many include roots: {} (max {})",
                          count, ::hgl::render::MAX_INCLUDE_ROOTS);
                return false;
            }

            // 先整体校验再落地：任何一根失败都保持原状（多根是「全有或全无」的配置）。
            OSString roots[::hgl::render::MAX_INCLUDE_ROOTS];
            for (uint32_t i = 0; i < count; ++i)
                if (!ResolveIncludeRootPath(paths[i], roots[i]))
                    return false;

            for (uint32_t i = 0; i < count; ++i)
            {
                const U8String utf8 = ToU8String(roots[i]);
                ::hgl::render::g_include_utf8[i] = AnsiString(
                    reinterpret_cast<const char *>(utf8.c_str()), utf8.Length());
            }

            // 文本表填满后才固化指针视图：此后不再赋值，c_str() 指针保持有效。
            for (uint32_t i = 0; i < count; ++i)
                ::hgl::render::g_include_ptrs[i] = ::hgl::render::g_include_utf8[i].c_str();

            for (uint32_t i = count; i < ::hgl::render::MAX_INCLUDE_ROOTS; ++i)
                ::hgl::render::g_include_ptrs[i] = nullptr;

            ::hgl::render::g_include_root = roots[0];
            ::hgl::render::g_include_root_count = count;
            ::hgl::render::compile_info.includes = ::hgl::render::g_include_ptrs;
            ::hgl::render::compile_info.includes_count = count;
            return true;
        }

        bool SetShaderIncludeRoot(const char *path)
        {
            const char *single = path;
            return SetShaderIncludeRoots(&single, 1);
        }

        OSString GetShaderIncludeRoot()
        {
            if (::hgl::render::g_include_root.IsEmpty())
            {
                // 优先解析 ShaderLibrary 挂载根（发行/开发包统一），未挂载回退物理路径。
                OSString root;
                if (!scene::assets::GetShaderLibraryRoot(root))
                    return {};
                const U8String root_utf8 = ToU8String(root);
                if (!SetShaderIncludeRoot(reinterpret_cast<const char *>(root_utf8.c_str())))
                    return {};
            }
            return ::hgl::render::g_include_root;
        }

        uint32_t GetShaderIncludeRootCount()
        {
            return ::hgl::render::g_include_root_count;
        }

        // 编译上下文锁（见 ShaderCompilerProfileAPI.h 声明处的约定）：
        // hgl::Mutex 不可重入，本文件内部路径（SetShaderIncludeRoots、
        // CompileShader）不加锁，由跨「切根→编译→恢复」序列的调用方
        // （DomainShaderBuildBackend）整体持有。
        static hgl::Mutex g_shader_compile_ctx_mutex;

        void LockShaderCompileContext()
        {
            g_shader_compile_ctx_mutex.Lock();
        }

        void UnlockShaderCompileContext()
        {
            g_shader_compile_ctx_mutex.Unlock();
        }
        }//namespace mtl

        namespace render
        {

        void FreeSPVData(SPVData *spv_data)
        {
            if(gsi)
                gsi->Free(spv_data);
        }

        bool ReflectSPVData(
            SPVData *spv_data,
            const uint32 shader_stage,
            const char *entrypoint,
            ValueArray<uint8> &flat_storage,
            ::ShaderFlatView &out_view)
        {
            flat_storage.Clear();
            out_view = {};

            if(!gsi
             || !spv_data
             || !spv_data->result
             || !spv_data->spv_data
             || spv_data->spv_length == 0
             || (spv_data->spv_length % sizeof(uint32)) != 0
             || !gsi->ParseSPV
             || !gsi->FreeParseSPVData
             || !gsi->CreateShaderFlat
             || !gsi->FreeShaderFlat)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] SPIR-V reflection API is unavailable");
                return false;
            }

            SPVParseData *parsed = gsi->ParseSPV(spv_data);
            if(!parsed)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] SPIR-V reflection failed");
                return false;
            }

            uint32_t flat_size = 0;
            uint8_t *flat_data = gsi->CreateShaderFlat(
                shader_stage, entrypoint, spv_data, parsed, &flat_size);
            if(!flat_data || flat_size == 0
             || flat_size > static_cast<uint32_t>(0x7fffffff))
            {
                if(flat_data)
                    gsi->FreeShaderFlat(flat_data);
                gsi->FreeParseSPVData(parsed);
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Failed to serialize SPIR-V reflection");
                return false;
            }

            const bool copied = flat_storage.Resize(static_cast<int>(flat_size));
            if(copied)
                std::memcpy(flat_storage.GetData(), flat_data, flat_size);

            gsi->FreeShaderFlat(flat_data);
            gsi->FreeParseSPVData(parsed);

            if(!copied)
            {
                flat_storage.Clear();
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Failed to allocate SPIR-V reflection storage");
                return false;
            }

            if(!ShaderFlatLoad(flat_storage.GetData(), flat_size, &out_view))
            {
                flat_storage.Clear();
                out_view = {};
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Serialized SPIR-V reflection is invalid");
                return false;
            }

            return true;
        }

        bool ReflectSPVData(
            const uint32 *spv_data,
            const size_t spv_size,
            const uint32 shader_stage,
            const char *entrypoint,
            ValueArray<uint8> &flat_storage,
            ::ShaderFlatView &out_view)
        {
            if(!spv_data
             || spv_size == 0
             || spv_size > static_cast<size_t>(uint32(-1))
             || (spv_size % sizeof(uint32)) != 0)
            {
                flat_storage.Clear();
                out_view = {};
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Invalid raw SPIR-V buffer for reflection");
                return false;
            }

            SPVData borrowed_spv{};
            borrowed_spv.result = true;
            borrowed_spv.spv_data = const_cast<uint32 *>(spv_data);
            borrowed_spv.spv_length = static_cast<uint32>(spv_size);
            return ReflectSPVData(
                &borrowed_spv,
                shader_stage,
                entrypoint,
                flat_storage,
                out_view);
        }

        bool GetSPVPushConstantEnd(
            const uint32 *spv_data,
            const size_t spv_size,
            const uint32 shader_stage,
            uint32 &out_end)
        {
            out_end = 0;

            ValueArray<uint8> flat_storage;
            ShaderFlatView view{};
            if(!ReflectSPVData(
                    spv_data,
                    spv_size,
                    shader_stage,
                    "main",
                    flat_storage,
                    view))
                return false;

            ::hgl::mtl::ShaderReflectionData reflection;
            if(!reflection.Extract(view)
             || !reflection.GetPushConstantEnd(out_end))
            {
                out_end = 0;
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Failed to extract reflected push-constant extent");
                return false;
            }

            return true;
        }

        static SPVData *CompileShaderBytes(const uint32_t type,const char *source,const size_t source_size,AnsiString *out_diagnostic)
        {
            if(out_diagnostic)
                out_diagnostic->Clear();

            if(!gsi)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] CompileShader failed: compiler not initialized (GLSLCompiler plugin unavailable?)");
                if(out_diagnostic)
                    *out_diagnostic = "compiler not initialized (GLSLCompiler plugin unavailable?)";
                return(nullptr);
            }

            if(!source||source_size==0)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] CompileShader failed: shader source is empty");
                if(out_diagnostic)
                    *out_diagnostic = "shader source is empty";
                return(nullptr);
            }

            for(size_t i=0;i<source_size;++i)
            {
                if(source[i]=='\0')
                {
                    MLogErrorF(ShaderCompiler,"[GLSLCompiler] CompileShader failed: shader source contains embedded NUL");
                    if(out_diagnostic)
                        *out_diagnostic = "shader source contains embedded NUL";
                    return(nullptr);
                }
            }

            size_t length=source_size;
            const ByteOrderMask bom=CheckBOM(source,length);

            if(bom==ByteOrderMask::UTF8)
            {
                source+=3;
                length-=3;

                if(length==0)
                {
                    MLogErrorF(ShaderCompiler,"[GLSLCompiler] CompileShader failed: shader source is empty after UTF-8 BOM");
                    if(out_diagnostic)
                        *out_diagnostic = "shader source is empty";
                    return(nullptr);
                }
            }
            else
            if(bom!=ByteOrderMask::NONE)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] CompileShader failed: unsupported BOM");
                if(out_diagnostic)
                    *out_diagnostic = "unsupported BOM";
                return(nullptr);
            }

            AnsiString terminated_source;
            if(length>static_cast<size_t>(0x7fffffff)
             ||!terminated_source.Insert(0,source,static_cast<int>(length)))
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] CompileShader failed: cannot copy shader source");
                if(out_diagnostic)
                    *out_diagnostic = "cannot copy shader source";
                return(nullptr);
            }

            SPVData *spv=gsi->Compile(type,terminated_source.c_str(),&compile_info);

            if(!spv)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] CompileShader failed: gsi->Compile returned null");
                if(out_diagnostic)
                    *out_diagnostic = "GLSLCompiler::Compile returned null";
                return(nullptr);
            }

            const bool result=spv->result;

            if(!result)
            {
                MLogErrorF(ShaderCompiler,"[GLSLCompiler] Compile failed: {}", spv->log ? spv->log : "");

                if(out_diagnostic)
                    *out_diagnostic = spv->log ? spv->log : "compile failed without a log";

                FreeSPVData(spv);
                return(nullptr);
            }

            return spv;
        }

        SPVData *CompileShader(const uint32_t type,const char *source,AnsiString *out_diagnostic)
        {
            if(!source)
                return CompileShaderBytes(type,nullptr,0,out_diagnostic);

            return CompileShaderBytes(type,source,static_cast<size_t>(hgl::strlen(source)),out_diagnostic);
        }

        SPVData *CompileShader(const uint32_t type,const shader::ShaderSourceView source,AnsiString *out_diagnostic)
        {
            if(source.Length()<=0)
                return CompileShaderBytes(type,source.Data(),0,out_diagnostic);

            return CompileShaderBytes(type,source.Data(),static_cast<size_t>(source.Length()),out_diagnostic);
        }

        SPVData *CompileShader(const uint32_t type,const shader::ShaderSourceView source)
        {
            return CompileShader(type,source,nullptr);
        }

        SPVData *CompileShader(const uint32_t type,const char *source)
        {
            return CompileShader(type,source,nullptr);
        }
    }//namespace render
}//namespace hgl
