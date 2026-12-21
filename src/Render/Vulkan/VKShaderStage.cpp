#include<hgl/render/contracts/ShaderStageDef.h>
#include<hgl/CoreType.h>
#include<hgl/type/Str.Comp.h>
#include<vulkan/vulkan.h>

static_assert(static_cast<uint32_t>(hgl::render::ShaderStage::Fragment) == VK_SHADER_STAGE_FRAGMENT_BIT);
static_assert(static_cast<uint32_t>(hgl::render::ShaderStage::Compute) == VK_SHADER_STAGE_COMPUTE_BIT);
static_assert(static_cast<uint32_t>(hgl::render::ShaderStage::Task) == VK_SHADER_STAGE_TASK_BIT_EXT);
static_assert(static_cast<uint32_t>(hgl::render::ShaderStage::Mesh) == VK_SHADER_STAGE_MESH_BIT_EXT);
static_assert(static_cast<uint32_t>(hgl::render::ShaderStage::MeshFragment) == hgl::render::kMeshFragment);
static_assert(hgl::render::kMeshFragment == (VK_SHADER_STAGE_MESH_BIT_EXT | VK_SHADER_STAGE_FRAGMENT_BIT));
static_assert(hgl::render::kTaskMeshFragment == (VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT | VK_SHADER_STAGE_FRAGMENT_BIT));

namespace hgl
{
    namespace render
    {
        namespace
        {
            struct ShaderStageFlagBitName
            {
               uint32_t                 flag;
               const char               name[32];
            };//struct ShaderStageFlagBitName

            constexpr const ShaderStageFlagBitName shader_stage_name_list[]=
            {
                {static_cast<uint32_t>(VK_SHADER_STAGE_FRAGMENT_BIT),                  "Fragment"      },
                {static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT),                   "Compute"       },
                {static_cast<uint32_t>(VK_SHADER_STAGE_TASK_BIT_NV),                   "Task"          },
                {static_cast<uint32_t>(VK_SHADER_STAGE_MESH_BIT_NV),                   "Mesh"          },
                {static_cast<uint32_t>(VK_SHADER_STAGE_RAYGEN_BIT_KHR),                "Raygen"        },
                {static_cast<uint32_t>(VK_SHADER_STAGE_ANY_HIT_BIT_KHR),               "AnyHit"        },
                {static_cast<uint32_t>(VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR),           "ClosestHit"    },
                {static_cast<uint32_t>(VK_SHADER_STAGE_MISS_BIT_KHR),                  "Miss"          },
                {static_cast<uint32_t>(VK_SHADER_STAGE_INTERSECTION_BIT_KHR),          "Intersection"  },
                {static_cast<uint32_t>(VK_SHADER_STAGE_CALLABLE_BIT_KHR),              "Callable"      },
                {static_cast<uint32_t>(VK_SHADER_STAGE_SUBPASS_SHADING_BIT_HUAWEI),    "SubpassShading"},
                {static_cast<uint32_t>(VK_SHADER_STAGE_CLUSTER_CULLING_BIT_HUAWEI),    "ClusterCulling"}
            };//

            constexpr const char UNKNOW_SHADER_STAGE_NAME[]="Unknow";
        }

        const char *GetShaderStageName(const uint32_t type)
        {
            if(type==0||type>static_cast<uint32_t>(VK_SHADER_STAGE_CLUSTER_CULLING_BIT_HUAWEI))
                return(UNKNOW_SHADER_STAGE_NAME);

            for(auto &ss:shader_stage_name_list)
                if(type==ss.flag)
                    return ss.name;

            return UNKNOW_SHADER_STAGE_NAME;
        }

        const uint GetShaderStageFlagBits(const char *str,int len)
        {
            if(!str||!*str)return(0);

            if(len<=0)
                len=hgl::strlen(str);

            if(len<=3)
                return(0);

            for(auto &ss:shader_stage_name_list)
                if(hgl::stricmp(str,ss.name,len)==0)
                    return ss.flag;

            return(0);
        }

        const uint GetShaderCountByBits(const uint32_t bits)
        {
            uint result=0;

            for(auto &ss:shader_stage_name_list)
            {
                if(bits&ss.flag)
                    ++result;
            }

            return result;
        }

        const uint GetMaxShaderStage(const uint32_t bits)
        {
            uint result=0;

            for(auto &ss:shader_stage_name_list)
            {
                if(bits&ss.flag)
                    result=ss.flag;
            }

            return result;
        }
    }//namespace render
}//namespace hgl
