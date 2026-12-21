#include<hgl/render/vulkan/DebugCaptureQueue.h>
#include<hgl/render/vulkan/DebugSnapshotQueue.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/VKBufferReadback.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/graph/CameraInfo.h>
#include<hgl/mtl/DebugViewMode.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/sync/Mutex.h>
#include<hgl/time/Time.h>
#include<hgl/type/ValueArray.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<cstdio>
#include<cstring>
#include<hgl/render/vulkan/VkContractAliases.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::render::vulkan
{
    namespace
    {
        /// 捕获目标注册表容量。渲染目标（swapchain/离屏/调试视图）与 Buffer 共用
        /// 同一注册表：实测一个示例即可占用 20+ 槽（约 12 个 cull/HZB/诊断缓冲 + 各类离屏
        /// 目标与 swapchain），旧值 16 在启动时必然耗尽并使缓冲捕获整体不可用。
        // P4：按 P0 §2.3 表接入全局行池/地址表与逐 world 实体/地址表后，注册目标数
        // 显著增加（多 world × 逐 world cull 缓冲 + 全局池）。64 槽在多 world 场景会
        // 耗尽，扩到 128 以容纳完整可安全注册资源表（容量为实现目标，见设计 §8）。
        constexpr uint32_t kMaxTargets=128;
        constexpr uint32_t kMaxRequests=16;
        constexpr uint32_t kMaxQueueTimeoutMs=30000;
        constexpr uint64_t kMaxCaptureBytes=256ull*1024*1024;
        constexpr uint64_t kMaxBufferCaptureBytes=4ull*1024*1024;
        struct Target
        {
            uint64_t id=0;
            bool color=false;
            bool depth=false;
            uint64_t frame_id=0;
            DebugCaptureQueue::Source source=DebugCaptureQueue::Source::Swapchain;
            IRenderTarget *bound_target=nullptr;
            Buffer *buffer=nullptr;
            uint64_t buffer_size=0;
            BufferUsageFlags buffer_usage=BufferUsageFlags{};
            uint32_t buffer_width=0;
            uint32_t buffer_height=0;
            uint32_t buffer_mip_count=0;
            bool buffer_reversed_z=false;
            uint64_t buffer_generation=0;
            uint64_t buffer_owner_world=0;
            const char *buffer_unavailable_reason=nullptr;
            AnsiString name;
            uint32_t color_count=0;
            VkFormat color_formats[8]{};
            VkFormat depth_format=VK_FORMAT_UNDEFINED;
            uint32_t debug_mode=0;
            DebugCaptureQueue::CameraSnapshot camera;
            bool clear_depth_valid=false;
            float clear_depth=0;
            // ── 批次 D：附件身份与事务来源 ────────────────────────────────
            /// 目标代次：任一附件的镜像身份变化（重建/resize）即自增，用于识别
            /// 「请求指向的已不是同一批图像」。
            uint64_t generation=1;
            /// 逐附件可捕获性快照。下标 0..kMaxColorAttachments-1 为颜色，
            /// 末位为深度。判定完全来自目标所有者提供的真实属性。
            DebugCaptureQueue::AttachmentInfo attachments[DebugCaptureQueue::kMaxColorAttachments+1]{};
            /// BeginFrame 冻结的帧身份（两世界交错时按目标各自盖章，不共享全局值）。
            DebugCaptureQueue::FrameSource frame_source;
            /// 本目标已发生的帧提交次数，捕获事务据此指明提交点。
            uint64_t submission_serial=0;
            bool details_set=false;
        };
        struct QueueState
        {
            hgl::Mutex lock;
            Target targets[kMaxTargets]{};
            DebugCaptureQueue::Result requests[kMaxRequests]{};
            /// 与 requests 同下标的捕获组记录：只有 result.is_group 为真时使用。
            DebugCaptureQueue::GroupResult groups[kMaxRequests]{};
            uint64_t next_target=1;
            uint64_t next_request=1;
            // 当前渲染帧的真实身份（由 WorldRenderRunner 在帧边界设置）。附件捕获据此
            // 盖章 source_world_id/source_frame_serial，与 HZB 缓冲捕获使用同一帧序列号域，
            // 使独立源深度与 HZB 金字塔可做同帧绑定（D4）。
            uint64_t frame_source_world=0;
            uint64_t frame_source_serial=0;
            uint64_t next_buffer_generation=1;
        };

        QueueState &CaptureQueueState()
        {
            static QueueState state;
            return state;
        }

        const Target *FindTarget(const QueueState &queue,uint64_t id)
        {
            if(!id) return nullptr;
            for(const Target &target:queue.targets)
                if(target.id==id) return &target;
            return nullptr;
        }

        /**
         * 注册表耗尽是容量状态，不是调用方的用法错误：只在首次发生时告警一次，
         * 并给出占用构成（渲染目标 vs 缓冲）便于定位。此前每次注册失败都打 GLogError，
         * 示例启动或缓冲重建时会逐条刷屏并掩盖真实原因。调用方必须已持有 queue.lock。
         */
        void ReportRegistryFullLocked(bool buffer_source)
        {
            static bool target_reported=false;
            static bool buffer_reported=false;
            bool &flag=buffer_source?buffer_reported:target_reported;
            if(flag) return;
            flag=true;

            const QueueState &queue=CaptureQueueState();
            uint32_t used=0,buffer_slots=0,target_slots=0;
            for(const Target &target:queue.targets)
            {
                if(!target.id) continue;
                ++used;
                if(target.source==DebugCaptureQueue::Source::Buffer) ++buffer_slots;
                else ++target_slots;
            }
            MLogWarningF(Vulkan,"[DebugCapture] 捕获注册表已满（{}）: {}/{} 槽位占用 = {} 渲染目标 + {} 缓冲；注册将返回 0，直到有目标释放。",
                        buffer_source?"Buffer":"Target",used,kMaxTargets,target_slots,buffer_slots);
        }

        void Expire(QueueState &queue)
        {
            const uint64_t now=hgl::GetUptimeMs();
            for(uint32_t i=0;i<kMaxRequests;++i)
            {
                DebugCaptureQueue::Result &result=queue.requests[i];
                if(result.state!=DebugCaptureQueue::State::Queued || now<result.expires_at_ms) continue;
                result.state=DebugCaptureQueue::State::Failed;
                result.error="queue_timeout";
                if(result.is_group)
                {
                    DebugCaptureQueue::GroupResult &group=queue.groups[i];
                    group.state=DebugCaptureQueue::State::Failed;
                    group.error="queue_timeout";
                }
            }
        }

        const char *StateName(DebugCaptureQueue::State state)
        {
            switch(state)
            {
                case DebugCaptureQueue::State::Queued: return "queued";
                case DebugCaptureQueue::State::Capturing: return "capturing";
                case DebugCaptureQueue::State::Succeeded: return "succeeded";
                case DebugCaptureQueue::State::Failed: return "failed";
                case DebugCaptureQueue::State::Cancelled: return "cancelled";
                default: return "empty";
            }
        }

        const char *Encoding(const DebugCaptureQueue::Result &result)
        {
            if(result.attachment==DebugCaptureQueue::Attachment::Depth)
            {
                switch(result.format)
                {
                    case VK_FORMAT_D32_SFLOAT:
                    case VK_FORMAT_D32_SFLOAT_S8_UINT: return "r32f";
                    case VK_FORMAT_D16_UNORM:
                    case VK_FORMAT_D16_UNORM_S8_UINT: return "d16_unorm";
                    case VK_FORMAT_X8_D24_UNORM_PACK32:
                    case VK_FORMAT_D24_UNORM_S8_UINT: return "d24_unorm_32";
                    default: return "unknown";
                }
            }
            switch(result.format)
            {
                case VK_FORMAT_R8G8B8A8_UNORM:
                case VK_FORMAT_R8G8B8A8_SRGB: return "rgba8";
                case VK_FORMAT_B8G8R8A8_UNORM:
                case VK_FORMAT_B8G8R8A8_SRGB: return "bgra8";
                case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return "a2bgr10";
                case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return "a2r10g10b10";
                case VK_FORMAT_R32G32B32A32_SFLOAT: return "rgba32f";
                case VK_FORMAT_R32G32B32A32_UINT: return "rgba32u";
                default: return "unknown";
            }
        }

        bool Finite(float value)
        {
            uint32_t bits=0;
            ::memcpy(&bits,&value,sizeof(bits));
            return (bits&0x7f800000u)!=0x7f800000u;
        }

        bool CameraFinite(const DebugCaptureQueue::CameraSnapshot &camera)
        {
            if(!Finite(camera.znear) || !Finite(camera.zfar)) return false;
            for(float value:camera.vp) if(!Finite(value)) return false;
            for(float value:camera.inverse_vp) if(!Finite(value)) return false;
            for(float value:camera.camera_world_pos) if(!Finite(value)) return false;
            return true;
        }

        void AppendFloats(AnsiString &json,const float *values,uint32_t count)
        {
            json+="[";
            for(uint32_t i=0;i<count;++i)
            {
                if(i) json+=",";
                char text[48];
                ::snprintf(text,sizeof(text),"%.9g",static_cast<double>(values[i]));
                json+=text;
            }
            json+="]";
        }

        void AppendJSONString(AnsiString &json,const char *value)
        {
            json+="\"";
            if(!value)
            {
                json+="\"";
                return;
            }
            for(const unsigned char *p=reinterpret_cast<const unsigned char *>(value);*p;++p)
            {
                if(*p=='"' || *p=='\\')
                {
                    char escaped[3]={'\\',static_cast<char>(*p),0};
                    json+=escaped;
                }
                else if(*p<0x20)
                {
                    char escaped[7];
                    ::snprintf(escaped,sizeof(escaped),"\\u%04x",static_cast<unsigned>(*p));
                    json+=escaped;
                }
                else
                {
                    char text[2]={static_cast<char>(*p),0};
                    json+=text;
                }
            }
            json+="\"";
        }

        void RecordDevice(DebugCaptureQueue::Result &result,const Device *device)
        {
            const PhysicalDevice *physical=device?device->GetPhyDevice():nullptr;
            if(!physical) return;
            const VkPhysicalDeviceProperties &properties=physical->GetProperties();
            auto &identity=result.device;
            identity.available=true;
            identity.vendor_id=properties.vendorID;
            identity.device_id=properties.deviceID;
            identity.device_type=static_cast<uint32_t>(properties.deviceType);
            identity.api_version=properties.apiVersion;
            identity.driver_version=properties.driverVersion;
            ::memcpy(identity.device_name,properties.deviceName,sizeof(identity.device_name));
            identity.device_name[sizeof(identity.device_name)-1]=0;
            const VkPhysicalDeviceVulkan12Properties &driver=physical->GetProperties12();
            if(driver.sType==VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES)
            {
                identity.driver_properties_available=true;
                identity.driver_id=static_cast<uint32_t>(driver.driverID);
                ::memcpy(identity.driver_name,driver.driverName,sizeof(identity.driver_name));
                ::memcpy(identity.driver_info,driver.driverInfo,sizeof(identity.driver_info));
                identity.driver_name[sizeof(identity.driver_name)-1]=0;
                identity.driver_info[sizeof(identity.driver_info)-1]=0;
            }
        }

        AnsiString MakeManifest(const DebugCaptureQueue::Result &result,const char *filename)
        {
            const char *base=::strrchr(filename,'/');
            const char *backslash=::strrchr(filename,'\\');
            if(backslash && (!base || backslash>base))
                base=backslash;
            if(result.attachment==DebugCaptureQueue::Attachment::Buffer)
            {
                AnsiString json="{\"schema\":\"ulre.buffer_capture.v1\",\"request_id\":";
                json+=AnsiString::numberOf(result.request_id);
                json+=",\"resource_id\":";
                json+=AnsiString::numberOf(result.target_id);
                json+=",\"frame_id\":";
                json+=AnsiString::numberOf(result.frame_id);
                json+=",\"source_world_id\":";
                json+=AnsiString::numberOf(result.source_world_id);
                json+=",\"source_frame_serial\":";
                json+=AnsiString::numberOf(result.source_frame_serial);
                json+=",\"resource_generation\":";
                json+=AnsiString::numberOf(result.buffer_generation);
                json+=",\"offset\":";
                json+=AnsiString::numberOf(result.buffer_offset);
                if(result.buffer_width && result.buffer_height)
                {
                    json+=",\"width\":";
                    json+=AnsiString::numberOf(result.buffer_width);
                    json+=",\"height\":";
                    json+=AnsiString::numberOf(result.buffer_height);
                }
                if(result.buffer_mip_count)
                {
                    json+=",\"mip_count\":";
                    json+=AnsiString::numberOf(result.buffer_mip_count);
                    json+=",\"data_format\":\"r32f_ssbo\"";
                    json+=",\"layout\":\"ceil_half_mip_chain\"";
                    json+=",\"reversed_z\":";
                    json+=result.buffer_reversed_z?"true":"false";
                }
                json+=",\"byte_count\":";
                json+=AnsiString::numberOf(result.byte_count);
                json+=",\"buffer_usage\":";
                json+=AnsiString::numberOf(result.buffer_usage.ToMask());
                json+=",\"byte_order\":\"opaque\",\"data_file\":";
                AppendJSONString(json,base?base+1:filename);
                json+="}";
                return json;
            }
            AnsiString json="{\"schema\":\"ulre.capture.v1\",\"request_id\":";
            json+=AnsiString::numberOf(result.request_id);
            json+=",\"target_id\":";
            json+=AnsiString::numberOf(result.target_id);
            json+=",\"frame_id\":";
            json+=AnsiString::numberOf(result.frame_id);
            json+=",\"device\":";
            if(!result.device.available)
                json+="null";
            else
            {
                const auto &device=result.device;
                json+="{\"vendor_id\":";
                json+=AnsiString::numberOf(device.vendor_id);
                json+=",\"device_id\":";
                json+=AnsiString::numberOf(device.device_id);
                json+=",\"device_type\":";
                json+=AnsiString::numberOf(device.device_type);
                json+=",\"api_version\":";
                json+=AnsiString::numberOf(device.api_version);
                json+=",\"driver_version\":";
                json+=AnsiString::numberOf(device.driver_version);
                json+=",\"device_name\":";
                AppendJSONString(json,device.device_name);
                json+=",\"driver_properties\":";
                if(!device.driver_properties_available)
                    json+="null";
                else
                {
                    json+="{\"driver_id\":";
                    json+=AnsiString::numberOf(device.driver_id);
                    json+=",\"driver_name\":";
                    AppendJSONString(json,device.driver_name);
                    json+=",\"driver_info\":";
                    AppendJSONString(json,device.driver_info);
                    json+="}";
                }
                json+="}";
            }
            json+=",\"source\":\"";
            json+=result.source==DebugCaptureQueue::Source::DebugView?"debug_view":
                  result.source==DebugCaptureQueue::Source::Offscreen?"offscreen":"swapchain";
            json+="\",\"debug_view_mode\":\"";
#if ULRE_ENABLE_DEBUG_VIEW
            json+=::hgl::mtl::GetDebugViewModeName(static_cast<::hgl::mtl::DebugViewMode>(result.debug_mode));
#else
            json+="unavailable";
#endif
            json+="\",\"attachment\":\"";
            json+=result.attachment==DebugCaptureQueue::Attachment::Color?"color":"depth";
            json+="\"";
            if(result.attachment_index)
            {
                json+=",\"attachment_index\":";
                json+=AnsiString::numberOf(result.attachment_index);
            }
            json+=",\"capture_id\":\"";
            json+=base?base+1:filename;
            json+="\",\"data_file\":\"";
            json+=base?base+1:filename;
            if(result.grouped)
            {
                json+="\",\"capture_group_id\":\"";
                json+=result.group_id;
            }
            json+="\",\"width\":";
            json+=AnsiString::numberOf(result.width);
            json+=",\"height\":";
            json+=AnsiString::numberOf(result.height);
            json+=",\"vk_format\":";
            json+=AnsiString::numberOf(static_cast<int>(result.format));
            json+=",\"encoding\":\"";
            json+=Encoding(result);
            json+="\"";
            if(result.format==VK_FORMAT_R32G32B32A32_UINT)
                json+=",\"channel_semantics\":[\"entity_index\",\"entity_generation\",\"part_row\",\"meshlet_descriptor_row\"]";
            json+=",\"color_space\":\"";
            json+=result.format==VK_FORMAT_R32G32B32A32_UINT?"unknown":
                  result.source==DebugCaptureQueue::Source::DebugView
                  && result.attachment==DebugCaptureQueue::Attachment::Color?"linear":
                  (result.format==VK_FORMAT_R8G8B8A8_SRGB || result.format==VK_FORMAT_B8G8R8A8_SRGB)
                  ?"srgb":"unknown";
            json+="\",\"byte_order\":\"little\",\"samples\":1,\"mip\":0,\"layer\":0,\"pixel_size\":";
            json+=AnsiString::numberOf(result.pixel_size);
            json+=",\"row_pitch\":";
            json+=AnsiString::numberOf(result.row_pitch);
            json+=",\"byte_count\":";
            json+=AnsiString::numberOf(result.byte_count);
            json+=",\"mask\":\"";
            json+=result.format==VK_FORMAT_R32G32B32A32_UINT?"unavailable":
                  result.source==DebugCaptureQueue::Source::DebugView
                  && result.attachment==DebugCaptureQueue::Attachment::Color?"alpha_nonzero":"unavailable";
            if(result.source==DebugCaptureQueue::Source::Offscreen)
                json+="\",\"viewport\":null";
            else
            {
                json+="\",\"viewport\":{\"x\":0,\"y\":0,\"width\":";
                json+=AnsiString::numberOf(result.width);
                json+=",\"height\":";
                json+=AnsiString::numberOf(result.height);
                json+=",\"min_depth\":0,\"max_depth\":1}";
            }
            if(result.attachment==DebugCaptureQueue::Attachment::Depth)
            {
                json+=",\"copy_aspect\":\"depth\",\"clear_depth\":";
                if(result.source==DebugCaptureQueue::Source::DebugView && result.camera.valid)
                    json+=result.camera.reversed_z?"0":"1";
                else if(result.clear_depth_valid)
                {
                    char value[48];
                    ::snprintf(value,sizeof(value),"%.9g",static_cast<double>(result.clear_depth));
                    json+=value;
                }
                else
                    json+="null";
            }
            json+=",\"camera_status\":\"";
            json+=result.camera.valid?"recorded":result.camera.ambiguous?"ambiguous":"unavailable";
            json+="\",\"camera\":";
            if(result.camera.valid)
            {
                // Camera-relative view/transform offsets are not enabled in the current camera path.
                json+="{\"source\":\"primitive_collect\",\"matrix_layout\":\"column_major\","
                      "\"position_space\":\"world_absolute\",\"projection_convention\":\"vulkan_rh_zo\","
                      "\"world_up\":\"z_up\",\"viewport_y\":\"positive_height\",\"vp\":";
                AppendFloats(json,result.camera.vp,16);
                json+=",\"inverse_vp\":";
                AppendFloats(json,result.camera.inverse_vp,16);
                json+=",\"camera_world_pos\":";
                AppendFloats(json,result.camera.camera_world_pos,3);
                char depth_range[96];
                ::snprintf(depth_range,sizeof(depth_range),",\"znear\":%.9g,\"zfar\":%.9g",
                           static_cast<double>(result.camera.znear),static_cast<double>(result.camera.zfar));
                json+=depth_range;
                json+=",\"reversed_z\":";
                json+=result.camera.reversed_z?"true":"false";
                json+="}";
            }
            else json+="null";
            if(result.source==DebugCaptureQueue::Source::DebugView
               && result.attachment==DebugCaptureQueue::Attachment::Color
               && result.debug_mode==static_cast<uint32_t>(::hgl::mtl::DebugViewMode::WorldPosition))
                json+=",\"position\":{\"space\":\"world_absolute\",\"origin\":[0,0,0],"
                      "\"coordinate_system\":\"right_handed_z_up\",\"representation\":\"ieee754_binary32\","
                      "\"format\":\"rgba32f\",\"mask\":\"alpha_nonzero\","
                      "\"precision_note\":\"float32 fragment output; no fixed physical error guarantee\"}";
            if(result.source==DebugCaptureQueue::Source::DebugView
               && result.attachment==DebugCaptureQueue::Attachment::Color
               && (result.debug_mode==static_cast<uint32_t>(::hgl::mtl::DebugViewMode::WorldNormal)
                   || result.debug_mode==static_cast<uint32_t>(::hgl::mtl::DebugViewMode::ShadingNormal)))
            {
                json+=",\"normal\":{\"space\":\"world\",\"encoding\":\"unorm01_to_signed_xyz\",\"source\":\"";
                json+=result.debug_mode==static_cast<uint32_t>(::hgl::mtl::DebugViewMode::WorldNormal)
                    ?"interpolated_vertex":"standard_opaque_shading";
                json+="\"}";
            }
            json+="}";
            return json;
        }

        bool WriteNew(const char *path,const void *data,int64 length,bool &created)
        {
            created=false;
            io::OpenFileOutputStream stream(ToOSString(path),io::FileOpenMode::Create);
            if(!stream) return false;
            created=true;
            return stream->Write(data,length)==length;
        }

        /// 把一段像素写成一组（raw + json）文件并原子重命名。
        /// @param kind      文件名后缀（"color"/"depth"/"buffer"/"color0"…）
        /// @param base_out  可选，回写生成文件的相对基名（不含扩展名），供组 manifest 引用
        bool SaveRange(DebugCaptureQueue::Result &result,const void *data,int64 length,const char *kind,
                       char *base_out,size_t base_capacity)
        {
            if(!filesystem::MakePath(OS_TEXT(".ulre-captures")))
                return false;
            const uint16_t endian=1;
            if(*reinterpret_cast<const uint8_t *>(&endian)!=1)
                return false;
            char base[192],raw[256],raw_tmp[256],meta[256],meta_tmp[256];
            const int length_name=::snprintf(base,sizeof(base),".ulre-captures%ccapture_%llu_%llu_%s",
                static_cast<char>(HGL_DIRECTORY_SEPARATOR),
                static_cast<unsigned long long>(hgl::GetTimeUs()),
                static_cast<unsigned long long>(result.request_id),
                kind);
            if(length_name<0 || static_cast<size_t>(length_name)>=sizeof(base))
                return false;
            ::snprintf(raw,sizeof(raw),"%s.raw",base);
            ::snprintf(raw_tmp,sizeof(raw_tmp),"%s.raw.tmp",base);
            ::snprintf(meta,sizeof(meta),"%s.json",base);
            ::snprintf(meta_tmp,sizeof(meta_tmp),"%s.json.tmp",base);
            if(result.grouped && result.attachment==DebugCaptureQueue::Attachment::Color
               && !result.group_id[0])
            {
                const char *filename=::strrchr(raw,static_cast<char>(HGL_DIRECTORY_SEPARATOR));
                filename=filename?filename+1:raw;
                if(::strlen(filename)>=sizeof(result.group_id)) return false;
                ::memcpy(result.group_id,filename,::strlen(filename)+1);
            }
            OSString cwd;
            if(!filesystem::GetCurrentPath(cwd))
                return false;
            const U8String raw_absolute=ToU8String(filesystem::JoinPathWithFilename(cwd,ToOSString(raw)));
            const U8String meta_absolute=ToU8String(filesystem::JoinPathWithFilename(cwd,ToOSString(meta)));
            if(raw_absolute.Length()>=sizeof(result.path)
               || meta_absolute.Length()>=sizeof(result.metadata_path))
                return false;
            if(filesystem::FileExist(ToOSString(raw)) || filesystem::FileExist(ToOSString(meta)))
                return false;
            bool created=false;
            if(!WriteNew(raw_tmp,data,length,created))
            {
                if(created) filesystem::FileDelete(ToOSString(raw_tmp));
                return false;
            }
            const AnsiString json=MakeManifest(result,raw);
            if(!WriteNew(meta_tmp,json.c_str(),json.Length(),created))
            {
                filesystem::FileDelete(ToOSString(raw_tmp));
                if(created) filesystem::FileDelete(ToOSString(meta_tmp));
                return false;
            }
            if(!filesystem::FileRename(ToOSString(raw),ToOSString(raw_tmp)))
            {
                filesystem::FileDelete(ToOSString(raw_tmp));
                filesystem::FileDelete(ToOSString(meta_tmp));
                return false;
            }
            if(!filesystem::FileRename(ToOSString(meta),ToOSString(meta_tmp)))
            {
                filesystem::FileDelete(ToOSString(raw));
                filesystem::FileDelete(ToOSString(meta_tmp));
                return false;
            }
            ::memcpy(result.path,raw_absolute.c_str(),raw_absolute.Length()+1);
            ::memcpy(result.metadata_path,meta_absolute.c_str(),meta_absolute.Length()+1);
            if(base_out && base_capacity)
            {
                const char *filename=::strrchr(base,static_cast<char>(HGL_DIRECTORY_SEPARATOR));
                filename=filename?filename+1:base;
                ::snprintf(base_out,base_capacity,"%s",filename);
            }
            return true;
        }

        bool Save(DebugCaptureQueue::Result &result,const ValueArray<uint8_t> &pixels)
        {
            return SaveRange(result,pixels.GetData(),pixels.GetTotalBytes(),
                             result.attachment==DebugCaptureQueue::Attachment::Color?"color":
                             result.attachment==DebugCaptureQueue::Attachment::Buffer?"buffer":"depth",
                             nullptr,0);
        }

        bool CaptureAttachment(IRenderTarget *target,DebugCaptureQueue::Result &result)
        {
            using Queue=DebugCaptureQueue;
            TextureReadbackInfo info;
            ValueArray<uint8_t> pixels;
            result.state=Queue::State::Failed;
            result.error="readback_failed";
            Texture2D *texture=result.attachment==Queue::Attachment::Color
                ?target->GetColorTexture(0):target->GetDepthTexture();
            if(texture)
            {
                result.format=texture->GetFormat();
                if(::strcmp(Encoding(result),"unknown")==0)
                {
                    result.error="unsupported_format";
                    return false;
                }
            }
            const VkExtent3D *extent=texture?texture->GetExtent():nullptr;
            uint32_t stride=texture?GetStrideByFormat(texture->GetFormat()):0;
            if(texture && result.attachment==Queue::Attachment::Depth)
            {
                if(texture->GetFormat()==VK_FORMAT_D16_UNORM
                   || texture->GetFormat()==VK_FORMAT_D16_UNORM_S8_UINT)
                    stride=2;
                else stride=4;
            }
            const bool too_large=extent && stride
                && uint64_t(extent->width)*extent->height>kMaxCaptureBytes/stride;
            if(too_large) result.error="capture_size_limit";
            const bool read=!too_large && (result.attachment==Queue::Attachment::Color
                ?ReadbackColorTarget(target,pixels,0,&info)
                :ReadbackDepthTarget(target,pixels,&info));
            if(!read) return false;
            result.width=info.width;
            result.height=info.height;
            result.pixel_size=info.pixel_size;
            result.row_pitch=info.row_pitch;
            result.format=info.format;
            result.byte_count=pixels.GetTotalBytes();
            if(!Save(result,pixels))
            {
                result.error="write_failed";
                return false;
            }
            result.state=Queue::State::Succeeded;
            result.error=nullptr;
            return true;
        }

        void RemoveCapture(const DebugCaptureQueue::Result &result)
        {
            if(result.path[0] && !filesystem::FileDelete(ToOSString(result.path)))
                MLogErrorF(Vulkan,"[DebugCapture] Failed to remove partial capture data");
            if(result.metadata_path[0] && !filesystem::FileDelete(ToOSString(result.metadata_path)))
                MLogErrorF(Vulkan,"[DebugCapture] Failed to remove partial capture manifest");
        }

        void RemoveFiles(const char *path,const char *metadata)
        {
            if(path && path[0] && !filesystem::FileDelete(ToOSString(path)))
                MLogErrorF(Vulkan,"[DebugCapture] Failed to remove group member data");
            if(metadata && metadata[0] && !filesystem::FileDelete(ToOSString(metadata)))
                MLogErrorF(Vulkan,"[DebugCapture] Failed to remove group member manifest");
        }

        /// 组内单个成员落盘后的事实（manifest 用它描述文件，不重复推断）
        struct GroupFile
        {
            char data[256]={};              ///<相对文件名（raw）
            char metadata[256]={};          ///<相对文件名（json）
            DebugCaptureQueue::Attachment attachment=DebugCaptureQueue::Attachment::Color;
            uint32_t index=0;
            uint32_t width=0,height=0;
            uint32_t pixel_size=0,row_pitch=0;
            uint64_t byte_count=0;
            VkFormat format=VK_FORMAT_UNDEFINED;
            bool published=false;
            const char *error=nullptr;
        };

        AnsiString MakeGroupManifest(const DebugCaptureQueue::GroupResult &group,
                                     const DebugCaptureQueue::Result &request,
                                     const GroupFile *files,uint32_t count,
                                     const char *group_id)
        {
            AnsiString json="{\"schema\":\"";
            json+=DebugCaptureQueue::kGroupSchema;
            json+="\",\"request_id\":";
            json+=AnsiString::numberOf(group.request_id);
            json+=",\"target_id\":";
            json+=AnsiString::numberOf(group.target_id);
            json+=",\"target_generation\":";
            json+=AnsiString::numberOf(group.target_generation);
            json+=",\"frame_id\":";
            json+=AnsiString::numberOf(group.frame_id);
            json+=",\"capture_group_id\":\"";
            // 组标识用「标识」而不是文件名，必须与成员清单里的 capture_group_id 完全一致，
            // 否则离线严格校验（ulre.capture_group.v1）会把真实产物判成跨组。
            json+=group_id;
            json+="\",\"same_frame\":true";
            json+=",\"source_world_id\":";
            json+=AnsiString::numberOf(group.source_world_id);
            json+=",\"source_frame_serial\":";
            json+=AnsiString::numberOf(group.source_frame_serial);
            json+=",\"submission_serial\":";
            json+=AnsiString::numberOf(group.submission_serial);
            json+=",\"source\":\"";
            json+=request.source==DebugCaptureQueue::Source::Swapchain?"swapchain":
                  request.source==DebugCaptureQueue::Source::Offscreen?"offscreen":
                  request.source==DebugCaptureQueue::Source::DebugView?"debug_view":"buffer";
            json+="\",\"device\":";
            if(!request.device.available) json+="null";
            else
            {
                const auto &device=request.device;
                json+="{\"available\":true,\"vendor_id\":"+AnsiString::numberOf(device.vendor_id);
                json+=",\"device_id\":"+AnsiString::numberOf(device.device_id);
                json+=",\"device_type\":"+AnsiString::numberOf(device.device_type);
                json+=",\"api_version\":"+AnsiString::numberOf(device.api_version);
                json+=",\"driver_version\":"+AnsiString::numberOf(device.driver_version);
                json+=",\"driver_properties_available\":";
                json+=device.driver_properties_available?"true":"false";
                json+=",\"driver_id\":"+AnsiString::numberOf(device.driver_id);
                json+=",\"device_name\":\"";
                json+=device.device_name;
                json+="\",\"driver_name\":\"";
                json+=device.driver_name;
                json+="\",\"driver_info\":\"";
                json+=device.driver_info;
                json+="\"}";
            }
            json+=",\"member_count\":"+AnsiString::numberOf(count);
            json+=",\"members\":[";
            for(uint32_t i=0;i<count;++i)
            {
                const GroupFile &file=files[i];
                if(i) json+=",";
                json+="{\"attachment\":\"";
                json+=file.attachment==DebugCaptureQueue::Attachment::Depth?"depth":"color";
                json+="\",\"index\":"+AnsiString::numberOf(file.index);
                json+=",\"published\":";
                json+=file.published?"true":"false";
                json+=",\"data_file\":";
                AppendJSONString(json,file.data);
                json+=",\"metadata_file\":";
                AppendJSONString(json,file.metadata);
                json+=",\"vk_format\":"+AnsiString::numberOf(static_cast<int>(file.format));
                json+=",\"width\":"+AnsiString::numberOf(file.width);
                json+=",\"height\":"+AnsiString::numberOf(file.height);
                json+=",\"pixel_size\":"+AnsiString::numberOf(file.pixel_size);
                json+=",\"row_pitch\":"+AnsiString::numberOf(file.row_pitch);
                json+=",\"byte_count\":"+AnsiString::numberOf(file.byte_count);
                if(file.attachment==DebugCaptureQueue::Attachment::Depth)
                    json+=",\"copy_aspect\":\"depth\"";
                if(file.error)
                {
                    json+=",\"error\":\"";
                    json+=file.error;
                    json+="\"";
                }
                json+="}";
            }
            json+="]}";
            return json;
        }

        /// 组请求在持锁期抓取的附件身份快照，出锁后据此复验（目标可能已被重建）
        struct GroupPlanEntry
        {
            DebugCaptureQueue::Attachment attachment=DebugCaptureQueue::Attachment::Color;
            uint32_t index=0;
            VkImage image=nullptr;
            VkFormat format=VK_FORMAT_UNDEFINED;
            uint32_t width=0,height=0;
        };

        struct GroupPlan
        {
            uint64_t generation=0;
            uint32_t count=0;
            GroupPlanEntry entries[DebugCaptureQueue::kMaxGroupMembers];
        };

        /// 一次批量读回 + 逐成员落盘 + 唯一发布点（组 manifest）
        void ProcessGroup(IRenderTarget *target,const GroupPlan &plan,
                          DebugCaptureQueue::Result &result,DebugCaptureQueue::GroupResult &group)
        {
            using Queue=DebugCaptureQueue;
            result.state=Queue::State::Failed;
            result.error="readback_failed";
            group.state=Queue::State::Failed;
            group.member_count=plan.count<=Queue::kMaxGroupMembers?plan.count:0;
            for(uint32_t i=0;i<plan.count;++i)
                group.members[i].error="readback_failed";
            if(plan.count>Queue::kMaxGroupMembers || !plan.count)
            {
                result.error="invalid_attachment_list";
                return;
            }
            TextureBatchReadbackItem items[Queue::kMaxGroupMembers];
            uint32_t count=0;
            for(uint32_t i=0;i<plan.count;++i)
            {
                const GroupPlanEntry &entry=plan.entries[i];
                Texture2D *texture=entry.attachment==Queue::Attachment::Color
                    ?target->GetColorTexture(entry.index):target->GetDepthTexture();
                const char *reason=nullptr;
                if(!texture)
                    reason=entry.attachment==Queue::Attachment::Color?"color_attachment_missing"
                                                                     :"depth_attachment_missing";
                else if((entry.image && texture->GetImage()!=entry.image)
                     || texture->GetFormat()!=entry.format)
                    reason="target_rebuilt";
                else
                {
                    const VkExtent3D *extent=texture->GetExtent();
                    if(entry.width && extent && (extent->width!=entry.width||extent->height!=entry.height))
                        reason="target_rebuilt";
                }
                if(reason)
                {
                    result.error=reason;
                    group.error=reason;
                    for(uint32_t m=0;m<plan.count;++m) group.members[m].error=reason;
                    return;
                }
                items[count++].texture=texture;
            }
            group.member_count=count;
            ValueArray<uint8_t> merged;
            const char *error=nullptr;
            if(!ReadbackTextureBatch(target->GetDevice(),items,count,merged,
                                     Queue::kMaxGroupBytes,kTextureBatchReadbackTimeoutMs,&error))
            {
                const char *reason=error?error:"readback_failed";
                result.error=reason;
                group.error=reason;
                for(uint32_t m=0;m<plan.count;++m) group.members[m].error=reason;
                return;
            }
            // 先定组名，成员的 capture_group_id 才能指向唯一发布点
            char group_base[192],group_relative[256],group_tmp[256],group_absolute[1024];
            OSString cwd;
            if(!filesystem::MakePath(OS_TEXT(".ulre-captures")) || !filesystem::GetCurrentPath(cwd))
            {
                result.error="write_failed";
                group.error="write_failed";
                return;
            }
            if(::snprintf(group_base,sizeof(group_base),"group_%llu_%llu",
                          static_cast<unsigned long long>(hgl::GetTimeUs()),
                          static_cast<unsigned long long>(result.request_id))<0)
            {
                result.error="write_failed";
                group.error="write_failed";
                return;
            }
            ::snprintf(group_relative,sizeof(group_relative),".ulre-captures%c%s.json",
                       static_cast<char>(HGL_DIRECTORY_SEPARATOR),group_base);
            // 头部请求也带上组标识：消费者查 get_capture_status 即可定位发布点，无需二次调用
            result.grouped=true;
            ::memcpy(result.group_id,group_base,sizeof(result.group_id)-1);
            result.group_id[sizeof(result.group_id)-1]=0;
            ::snprintf(group_tmp,sizeof(group_tmp),"%s.tmp",group_relative);
            const U8String group_absolute_u8=
                ToU8String(filesystem::JoinPathWithFilename(cwd,ToOSString(group_relative)));
            if(group_absolute_u8.Length()>=sizeof(group_absolute))
            {
                result.error="write_failed";
                group.error="write_failed";
                return;
            }
            ::memcpy(group_absolute,group_absolute_u8.c_str(),group_absolute_u8.Length()+1);

            GroupFile files[Queue::kMaxGroupMembers];
            bool group_ok=true;
            for(uint32_t i=0;i<count;++i)
            {
                const GroupPlanEntry &entry=plan.entries[i];
                const TextureReadbackInfo &info=items[i].info;
                GroupFile &file=files[i];
                file.attachment=entry.attachment;
                file.index=entry.index;
                file.format=info.format;
                file.width=info.width;
                file.height=info.height;
                file.pixel_size=info.pixel_size;
                file.row_pitch=info.row_pitch;
                file.byte_count=info.valid?items[i].byte_count:0;
                group.members[i].attachment=entry.attachment;
                group.members[i].index=entry.index;
                if(items[i].offset+items[i].byte_count>merged.GetTotalBytes())
                {
                    result.error="readback_failed";
                    group.error="readback_failed";
                    group_ok=false;
                    break;
                }
                Queue::Result member=result;
                member.is_group=false;
                member.grouped=true;
                member.attachment=entry.attachment;
                member.attachment_index=entry.attachment==Queue::Attachment::Color?entry.index:0;
                member.width=info.width;
                member.height=info.height;
                member.pixel_size=info.pixel_size;
                member.row_pitch=info.row_pitch;
                member.format=info.format;
                member.byte_count=items[i].byte_count;
                ::memcpy(member.group_id,group_base,sizeof(member.group_id)-1);
                member.group_id[sizeof(member.group_id)-1]=0;
                char kind[32];
                ::snprintf(kind,sizeof(kind),"%s%u",
                           entry.attachment==Queue::Attachment::Color?"color":"depth",
                           entry.attachment==Queue::Attachment::Color?entry.index:0);
                const bool ok=SaveRange(member,
                                        static_cast<const uint8_t *>(merged.GetData())+items[i].offset,
                                        static_cast<int64>(items[i].byte_count),kind,nullptr,0);
                if(!ok)
                {
                    member.error="write_failed";
                    result.error="write_failed";
                    group.error="write_failed";
                    group.members[i].error="write_failed";
                    group_ok=false;
                    break;
                }
                file.published=true;
                const char *raw_name=::strrchr(member.path,static_cast<char>(HGL_DIRECTORY_SEPARATOR));
                ::snprintf(file.data,sizeof(file.data),"%s",raw_name?raw_name+1:member.path);
                const char *meta_name=::strrchr(member.metadata_path,
                                                static_cast<char>(HGL_DIRECTORY_SEPARATOR));
                ::snprintf(file.metadata,sizeof(file.metadata),"%s",meta_name?meta_name+1:member.metadata_path);
                ::memcpy(group.members[i].path,member.path,sizeof(group.members[i].path)-1);
                group.members[i].path[sizeof(group.members[i].path)-1]=0;
                ::memcpy(group.members[i].metadata_path,member.metadata_path,
                         sizeof(group.members[i].metadata_path)-1);
                group.members[i].metadata_path[sizeof(group.members[i].metadata_path)-1]=0;
                group.members[i].published=true;
                group.members[i].error=nullptr;
            }
            if(group_ok)
            {
                group.member_count=count;
                const AnsiString manifest=MakeGroupManifest(group,result,files,count,group_base);
                bool created=false;
                if(!WriteNew(group_tmp,manifest.c_str(),manifest.Length(),created)
                   || !filesystem::FileRename(ToOSString(group_relative),ToOSString(group_tmp)))
                {
                    if(created) filesystem::FileDelete(ToOSString(group_tmp));
                    result.error="write_failed";
                    group.error="write_failed";
                    group_ok=false;
                }
            }
            if(!group_ok)
            {
                // 失败只清理本次请求自己产出的文件；发布点未落地即整组失败
                for(uint32_t i=0;i<count;++i)
                {
                    if(!files[i].published) continue;
                    RemoveFiles(group.members[i].path,group.members[i].metadata_path);
                    files[i].published=false;
                    group.members[i].published=false;
                    group.members[i].path[0]=0;
                    group.members[i].metadata_path[0]=0;
                }
                group.state=Queue::State::Failed;
                return;
            }
            group.manifest_path[sizeof(group.manifest_path)-1]=0;
            ::memcpy(group.manifest_path,group_absolute,::strlen(group_absolute)+1);
            group.state=Queue::State::Succeeded;
            group.error=nullptr;
            result.state=Queue::State::Succeeded;
            result.error=nullptr;
        }
    }

    void DebugCaptureQueue::BeginFrame(uint64_t target_id,uint64_t frame_id,uint32_t debug_mode)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(Target &target:queue.targets)
            if(target.id==target_id && target_id)
            {
                target.frame_id=frame_id;
                target.debug_mode=debug_mode;
                target.camera=CameraSnapshot{};
                target.clear_depth_valid=false;
                ++target.submission_serial;
                // 冻结本目标本次帧事务的来源身份。此后即便另一世界的帧边界改写了全局值，
                // 本目标排队中的请求也不会被盖上别的世界的章（D1）。
                target.frame_source.valid=queue.frame_source_world && queue.frame_source_serial;
                target.frame_source.world_id=queue.frame_source_world;
                target.frame_source.frame_serial=queue.frame_source_serial;
                return;
            }
    }

    void DebugCaptureQueue::SetFrameSource(uint64_t world_id,uint64_t frame_serial)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        queue.frame_source_world=world_id;
        queue.frame_source_serial=frame_serial;
    }

    void DebugCaptureQueue::RecordDepthClear(uint64_t target_id,bool full_clear,float value)
    {
        if(!target_id) return;
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(Target &target:queue.targets)
            if(target.id==target_id && target.frame_id)
            {
                target.clear_depth_valid=full_clear && Finite(value) && value>=0.0f && value<=1.0f;
                target.clear_depth=value;
                return;
            }
    }

    void DebugCaptureQueue::RecordCamera(uint64_t target_id,const ::hgl::graph::CameraInfo *camera)
    {
        if(!camera || !target_id) return;
        CameraSnapshot snapshot;
        snapshot.valid=true;
        ::memcpy(snapshot.vp,&camera->vp[0][0],sizeof(snapshot.vp));
        ::memcpy(snapshot.inverse_vp,&camera->inverse_vp[0][0],sizeof(snapshot.inverse_vp));
        snapshot.camera_world_pos[0]=camera->camera_world_pos.x;
        snapshot.camera_world_pos[1]=camera->camera_world_pos.y;
        snapshot.camera_world_pos[2]=camera->camera_world_pos.z;
        snapshot.znear=camera->znear;
        snapshot.zfar=camera->zfar;
        snapshot.reversed_z=camera->use_reversed_z;

        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(Target &target:queue.targets)
            if(target.id==target_id && target.frame_id)
            {
                if(target.camera.ambiguous) return;
                if(!target.camera.valid)
                    target.camera=snapshot;
                else if(::memcmp(target.camera.vp,snapshot.vp,sizeof(snapshot.vp))!=0
                     || ::memcmp(target.camera.inverse_vp,snapshot.inverse_vp,sizeof(snapshot.inverse_vp))!=0
                     || ::memcmp(target.camera.camera_world_pos,snapshot.camera_world_pos,sizeof(snapshot.camera_world_pos))!=0
                     || target.camera.znear!=snapshot.znear || target.camera.zfar!=snapshot.zfar
                     || target.camera.reversed_z!=snapshot.reversed_z)
                {
                    target.camera.valid=false;
                    target.camera.ambiguous=true;
                }

                return;
            }
    }

    bool DebugCaptureQueue::CopyCamera(uint64_t from_target,uint64_t to_target,uint64_t frame_id)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        const Target *source=FindTarget(queue,from_target);
        if(!source || source->frame_id!=frame_id || !source->camera.valid || source->camera.ambiguous)
            return false;
        for(Target &target:queue.targets)
            if(target.id==to_target && target.frame_id==frame_id)
            {
                target.camera=source->camera;
                return true;
            }
        return false;
    }

    uint64_t DebugCaptureQueue::RegisterTarget(bool color,bool depth,Source source,IRenderTarget *bound_target,
                                               const char *name)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(Target &target:queue.targets)
            if(!target.id)
            {
                if(!queue.next_target) return 0;
                target.id=queue.next_target++;
                target.color=color;
                target.depth=depth;
                target.source=source;
                target.bound_target=bound_target;
                if(name) target.name=name;
                return target.id;
            }
        ReportRegistryFullLocked(false);
        return 0;
    }

    uint64_t DebugCaptureQueue::RegisterBuffer(Buffer *buffer,const char *name,
                                               uint32_t buffer_width,uint32_t buffer_height,
                                               uint32_t buffer_mip_count,bool buffer_reversed_z,
                                               uint64_t owner_world)
    {
        if(!ULRE_DEBUG_ON(DebugBridge))
            return 0;
        if(!buffer || !buffer->GetBuffer())
        {
            MLogErrorF(Vulkan,"[DebugCapture] Cannot register an invalid buffer");
            return 0;
        }
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        if(!queue.next_target || buffer->debug_capture_id)
        {
            MLogErrorF(Vulkan,"[DebugCapture] Buffer already registered or resource IDs exhausted");
            return 0;
        }
        for(Target &target:queue.targets)
            if(!target.id)
            {
                target=Target{};
                target.id=queue.next_target++;
                target.source=Source::Buffer;
                target.buffer=buffer;
                target.buffer_size=buffer->GetBufferSize();
                target.buffer_usage=buffer->GetUsage();
                target.buffer_width=buffer_width;
                target.buffer_height=buffer_height;
                target.buffer_mip_count=buffer_mip_count;
                target.buffer_reversed_z=buffer_reversed_z;
                target.buffer_generation=queue.next_buffer_generation++;
                target.buffer_owner_world=owner_world;
                if(name) target.name=name;
                buffer->debug_capture_id=target.id;
                return target.id;
            }
        ReportRegistryFullLocked(true);
        return 0;
    }

    uint64_t DebugCaptureQueue::RegisterBufferMeta(const char *name,uint64_t size,BufferUsageFlags usage,
                                                   uint64_t owner_world,const char *unavailable_reason)
    {
        if(!ULRE_DEBUG_ON(DebugBridge))
            return 0;
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        if(!queue.next_target)
        {
            MLogErrorF(Vulkan,"[DebugCapture] Resource IDs exhausted");
            return 0;
        }
        for(Target &target:queue.targets)
            if(!target.id)
            {
                target=Target{};
                target.id=queue.next_target++;
                target.source=Source::Buffer;
                target.buffer_size=size;
                target.buffer_usage=usage;
                target.buffer_generation=queue.next_buffer_generation++;
                target.buffer_owner_world=owner_world;
                target.buffer_unavailable_reason=unavailable_reason;
                if(name) target.name=name;
                return target.id;
            }
        ReportRegistryFullLocked(true);
        return 0;
    }

    bool DebugCaptureQueue::UpdateBufferMeta(uint64_t resource_id,uint64_t size,BufferUsageFlags usage,
                                             uint64_t owner_world,const char *unavailable_reason)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(Target &target:queue.targets)
            if(target.id==resource_id && target.source==Source::Buffer)
            {
                target.buffer_size=size;
                target.buffer_usage=usage;
                target.buffer_owner_world=owner_world;
                target.buffer_unavailable_reason=unavailable_reason;
                return true;
            }
        return false;
    }

    void DebugCaptureQueue::BumpBufferGeneration(uint64_t resource_id)
    {
        bool changed=false;
        {
            QueueState &queue=CaptureQueueState();
            hgl::MutexLock lock(&queue.lock);
            for(Target &target:queue.targets)
                if(target.id==resource_id && target.source==Source::Buffer)
                {
                    target.buffer_generation=queue.next_buffer_generation++;
                    changed=true;
                    break;
                }
        }
        // 锁外通知，避免与快照模块形成锁嵌套
        if(changed)
            DebugSnapshotQueue::OnResourceChanged(resource_id);
    }

    bool DebugCaptureQueue::GetBufferInfo(uint64_t resource_id,CaptureBufferInfo &info)
    {
        info=CaptureBufferInfo{};
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        const Target *target=FindTarget(queue,resource_id);
        if(!target || target->source!=Source::Buffer)
            return false;
        info.registered=true;
        info.has_buffer=target->buffer!=nullptr;
        info.owner_world=target->buffer_owner_world;
        info.generation=target->buffer_generation;
        info.size=target->buffer_size;
        info.usage=target->buffer_usage;
        info.transfer_src=target->buffer_usage.Has(BufferUsageFlagBits::eTransferSrc);
        info.unavailable_reason=target->buffer_unavailable_reason;
        info.name=target->name;
        return true;
    }

    Buffer *DebugCaptureQueue::AcquireSnapshotSource(uint64_t resource_id,uint64_t generation)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        const Target *target=FindTarget(queue,resource_id);
        if(!target || target->source!=Source::Buffer)
            return nullptr;
        if(target->buffer_generation!=generation || !target->buffer)
            return nullptr;
        if(!target->buffer_usage.Has(BufferUsageFlagBits::eTransferSrc) || target->buffer_unavailable_reason)
            return nullptr;
        return target->buffer;
    }

    AnsiString DebugCaptureQueue::GetBuffersJSON()
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        AnsiString json="{\"valid\":true,\"buffers\":[";
        bool first=true;
        for(const Target &target:queue.targets)
            if(target.id && target.source==Source::Buffer)
            {
                if(!first) json+=",";
                first=false;
                json+="{\"resource_id\":";
                json+=AnsiString::numberOf(target.id);
                json+=",\"name\":";
                AppendJSONString(json,target.name.c_str());
                json+=",\"size\":";
                json+=AnsiString::numberOf(target.buffer_size);
                json+=",\"resource_generation\":";
                json+=AnsiString::numberOf(target.buffer_generation);
                json+=",\"usage\":";
                json+=AnsiString::numberOf(target.buffer_usage.ToMask());
                json+=",\"owner_world\":";
                json+=AnsiString::numberOf(target.buffer_owner_world);
                const bool transfer_src=target.buffer_usage.Has(BufferUsageFlagBits::eTransferSrc);
                json+=",\"transfer_src\":";
                json+=transfer_src?"true":"false";
                // 能力表明确不可用原因：显式原因优先；否则缺少 TRANSFER_SRC 的已注册
                // 缓冲标记 transfer_src_missing（与快照拒绝原因一致，见
                // DebugSnapshotQueue::CollectAndArm）。仅对缓冲源生效——渲染目标的可读回性
                // 由 format/layout 决定，不适用 usage 判据。
                const char *reason=target.buffer_unavailable_reason;
                if(!reason && !transfer_src && target.source==Source::Buffer)
                    reason="transfer_src_missing";
                if(reason)
                {
                    json+=",\"unavailable_reason\":";
                    AppendJSONString(json,reason);
                }
                if(target.buffer_width && target.buffer_height)
                {
                    json+=",\"width\":";
                    json+=AnsiString::numberOf(target.buffer_width);
                    json+=",\"height\":";
                    json+=AnsiString::numberOf(target.buffer_height);
                }
                if(target.buffer_mip_count)
                {
                    json+=",\"mip_count\":";
                    json+=AnsiString::numberOf(target.buffer_mip_count);
                    json+=",\"data_format\":\"r32f_ssbo\"";
                    json+=",\"layout\":\"ceil_half_mip_chain\"";
                    json+=",\"reversed_z\":";
                    json+=target.buffer_reversed_z?"true":"false";
                }
                json+=",\"available\":";
                const BufferUsageFlags required =
                    BufferUsageFlagBits::eStorageBuffer | BufferUsageFlagBits::eTransferSrc;
                json+=(target.buffer_size && target.buffer_usage.Has(required))?"true}":"false}";
            }
        json+="],\"max_capture_bytes\":";
        json+=AnsiString::numberOf(kMaxBufferCaptureBytes);
        json+=",\"alignment\":4}";
        return json;
    }

    uint64_t DebugCaptureQueue::RequestBuffer(uint64_t resource_id,uint64_t offset,uint64_t size,
                                              const char **error,uint32_t timeout_ms)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        Expire(queue);
        if(error) *error=nullptr;
        const Target *target=FindTarget(queue,resource_id);
        const BufferUsageFlags required =
            BufferUsageFlagBits::eStorageBuffer | BufferUsageFlagBits::eTransferSrc;
        const char *failure=nullptr;
        if(!timeout_ms || timeout_ms>kMaxQueueTimeoutMs) failure="invalid_timeout";
        else if(!target || target->source!=Source::Buffer) failure="unknown_resource";
        else if(!target->buffer_size || !target->buffer_usage.Has(required)) failure="buffer_unavailable";
        else if(!size || size>kMaxBufferCaptureBytes || (offset&3) || (size&3)
                || offset>target->buffer_size || size>target->buffer_size-offset) failure="invalid_range";
        else if(!queue.next_request) failure="request_id_exhausted";
        if(failure)
        {
            if(error) *error=failure;
            return 0;
        }
        for(Result &result:queue.requests)
            if(result.state==State::Empty)
            {
                result=Result{};
                result.request_id=queue.next_request++;
                result.target_id=resource_id;
                result.source=Source::Buffer;
                result.attachment=Attachment::Buffer;
                result.buffer_offset=offset;
                result.byte_count=size;
                result.buffer_usage=target->buffer_usage;
                result.state=State::Queued;
                result.expires_at_ms=hgl::GetUptimeMs()+timeout_ms;
                return result.request_id;
            }
        if(error) *error="queue_full";
        return 0;
    }

    bool DebugCaptureQueue::SupportsFormat(VkFormat format,Attachment attachment)
    {
        if(attachment!=Attachment::Color && attachment!=Attachment::Depth)
            return false;
        Result result;
        result.format=format;
        result.attachment=attachment;
        return ::strcmp(Encoding(result),"unknown")!=0;
    }

    uint32_t DebugCaptureQueue::FormatPixelSize(VkFormat format,bool color)
    {
        if(!color)
        {
            // 与 VKTextureReadback 的深度换算保持一致：D16 系 2 字节，D24/D32 系 4 字节。
            switch(format)
            {
                case VK_FORMAT_D16_UNORM:
                case VK_FORMAT_D16_UNORM_S8_UINT: return 2;
                case VK_FORMAT_X8_D24_UNORM_PACK32:
                case VK_FORMAT_D24_UNORM_S8_UINT:
                case VK_FORMAT_D32_SFLOAT:
                case VK_FORMAT_D32_SFLOAT_S8_UINT: return 4;
                default: return 0;
            }
        }
        Result probe;
        probe.attachment=Attachment::Color;
        probe.format=format;
        const char *encoding=Encoding(probe);
        if(!::strcmp(encoding,"rgba32f") || !::strcmp(encoding,"rgba32u")) return 16;
        if(!::strcmp(encoding,"rgba8") || !::strcmp(encoding,"bgra8")
           || !::strcmp(encoding,"a2bgr10") || !::strcmp(encoding,"a2r10g10b10")) return 4;
        return 0;
    }

    void DebugCaptureQueue::SetOffscreenDetails(uint64_t target_id,const VkFormat *colors,
                                                 uint32_t count,VkFormat depth,bool can_color,bool can_depth)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(Target &target:queue.targets)
            if(target.id==target_id && target_id && target.source==Source::Offscreen)
            {
                const bool changed=target.color_count!=count || target.depth_format!=depth;
                for(Result &result:queue.requests)
                    if(result.target_id==target_id && result.state==State::Queued)
                    {
                        result.state=State::Failed;
                        result.error="target_rebuilt";
                    }
                if(changed) ++target.generation;
                target.color=can_color;
                target.depth=can_depth;
                target.color_count=count;
                for(uint32_t i=0;i<8;++i)
                {
                    const VkFormat format=colors && i<count?colors[i]:VK_FORMAT_UNDEFINED;
                    target.color_formats[i]=format;
                    // 目标所有者若尚未用 SetAttachments 提供逐附件真值，这里按旧契约保守推断：
                    // 只有下标 0 沿用 can_color，其余附件明确标记为「未登记能力」而非「不可用」。
                    AttachmentInfo &info=target.attachments[i];
                    if(!info.declared)
                    {
                        info.registered=format!=VK_FORMAT_UNDEFINED;
                        info.format=format;
                        info.transfer_src=i==0 && can_color && format!=VK_FORMAT_UNDEFINED;
                        info.format_supported=i==0 && can_color && format!=VK_FORMAT_UNDEFINED;
                        info.unavailable_reason=i==0
                            ?(can_color?nullptr:"readback_unsupported")
                            :"capability_undeclared";
                    }
                }
                {
                    AttachmentInfo &info=target.attachments[kMaxColorAttachments];
                    target.depth_format=depth;
                    if(!info.declared)
                    {
                        info.registered=depth!=VK_FORMAT_UNDEFINED;
                        info.format=depth;
                        info.transfer_src=can_depth && depth!=VK_FORMAT_UNDEFINED;
                        info.format_supported=can_depth && depth!=VK_FORMAT_UNDEFINED;
                        info.unavailable_reason=can_depth?nullptr:"readback_unsupported";
                    }
                }
                target.details_set=true;
                return;
            }
    }

    void DebugCaptureQueue::SetAttachments(uint64_t target_id,const AttachmentInfo *colors,uint32_t color_count,
                                           const AttachmentInfo *depth)
    {
        if(!target_id || color_count>kMaxColorAttachments) return;
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(Target &target:queue.targets)
            if(target.id==target_id)
            {
                bool rebuilt=false;
                for(uint32_t i=0;i<kMaxColorAttachments;++i)
                {
                    AttachmentInfo &slot=target.attachments[i];
                    const AttachmentInfo *incoming=colors && i<color_count?colors+i:nullptr;
                    if(!incoming)
                    {
                        if(slot.declared && slot.registered) rebuilt=true;
                        slot=AttachmentInfo{};
                        continue;
                    }
                    if(slot.declared && (slot.image!=incoming->image || slot.image_serial!=incoming->image_serial
                       || slot.format!=incoming->format || slot.width!=incoming->width
                       || slot.height!=incoming->height)) rebuilt=true;
                    slot=*incoming;
                    slot.declared=true;
                }
                {
                    AttachmentInfo &slot=target.attachments[kMaxColorAttachments];
                    if(!depth)
                    {
                        if(slot.declared && slot.registered) rebuilt=true;
                        slot=AttachmentInfo{};
                    }
                    else
                    {
                        if(slot.declared && (slot.image!=depth->image || slot.image_serial!=depth->image_serial
                           || slot.format!=depth->format || slot.width!=depth->width
                           || slot.height!=depth->height)) rebuilt=true;
                        slot=*depth;
                        slot.declared=true;
                    }
                }
                target.color_count=color_count;
                for(uint32_t i=0;i<kMaxColorAttachments;++i)
                    target.color_formats[i]=target.attachments[i].registered?target.attachments[i].format
                                                                            :VK_FORMAT_UNDEFINED;
                target.depth_format=depth&&depth->registered?depth->format:VK_FORMAT_UNDEFINED;
                target.color=target.attachments[0].registered && target.attachments[0].transfer_src;
                target.depth=target.attachments[kMaxColorAttachments].registered
                            && target.attachments[kMaxColorAttachments].transfer_src;
                target.details_set=true;
                if(rebuilt)
                {
                    ++target.generation;
                    for(uint32_t i=0;i<kMaxRequests;++i)
                    {
                        Result &result=queue.requests[i];
                        if(result.target_id==target_id && result.state==State::Queued)
                        {
                            result.state=State::Failed;
                            result.error="target_rebuilt";
                            if(result.is_group)
                            {
                                queue.groups[i].state=State::Failed;
                                queue.groups[i].error="target_rebuilt";
                            }
                        }
                    }
                }
                return;
            }
    }

    void DebugCaptureQueue::UpdateFrameAttachments(uint64_t target_id,const AttachmentInfo *colors,uint32_t color_count,
                                                    const AttachmentInfo *depth)
    {
        if(!target_id || color_count>kMaxColorAttachments) return;
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(Target &target:queue.targets)
            if(target.id==target_id)
            {
                for(uint32_t i=0;i<kMaxColorAttachments;++i)
                {
                    AttachmentInfo &slot=target.attachments[i];
                    if(colors && i<color_count)
                    {
                        slot=colors[i];
                        slot.declared=true;
                    }
                    else
                        slot=AttachmentInfo{};
                }
                {
                    AttachmentInfo &slot=target.attachments[kMaxColorAttachments];
                    if(depth)
                    {
                        slot=*depth;
                        slot.declared=true;
                    }
                    else
                        slot=AttachmentInfo{};
                }
                target.color_count=color_count;
                for(uint32_t i=0;i<kMaxColorAttachments;++i)
                    target.color_formats[i]=target.attachments[i].registered?target.attachments[i].format
                                                                            :VK_FORMAT_UNDEFINED;
                target.depth_format=depth&&depth->registered?depth->format:VK_FORMAT_UNDEFINED;
                target.color=target.attachments[0].registered && target.attachments[0].transfer_src;
                target.depth=target.attachments[kMaxColorAttachments].registered
                            && target.attachments[kMaxColorAttachments].transfer_src;
                target.details_set=true;
                return;
            }
    }

    uint64_t DebugCaptureQueue::GetTargetGeneration(uint64_t target_id)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        const Target *target=FindTarget(queue,target_id);
        return target?target->generation:0;
    }

    bool DebugCaptureQueue::GetAttachmentInfo(uint64_t target_id,uint32_t slot,AttachmentInfo &out)
    {
        if(slot>kMaxColorAttachments) return false;
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        const Target *target=FindTarget(queue,target_id);
        if(!target) return false;
        out=target->attachments[slot];
        return out.registered;
    }

    /// 附件是否可作为捕获成员：完全依据目标登记的逐附件真值，不按「数量」推断。
    /// @return nullptr 表示可捕获；否则为稳定拒绝原因
    static const char *AttachmentRejection(const Target &target,uint32_t slot,bool want_color)
    {
        if(!target.details_set) return want_color?"color_attachment_missing":"depth_attachment_missing";
        const DebugCaptureQueue::AttachmentInfo &info=target.attachments[slot];
        if(!info.registered)
            return info.unavailable_reason?info.unavailable_reason
                :(want_color?"color_attachment_missing":"depth_attachment_missing");
        if(!info.transfer_src)
            return info.unavailable_reason?info.unavailable_reason:"attachment_not_transfer_src";
        if(!info.format_supported)
            return info.unavailable_reason?info.unavailable_reason:"readback_unsupported";
        if(!info.width || !info.height) return "attachment_extent_unknown";
        const uint64_t pitch=info.row_pitch
            ?info.row_pitch
            :static_cast<uint64_t>(info.width)*DebugCaptureQueue::FormatPixelSize(info.format,want_color);
        if(!pitch) return "readback_unsupported";
        if(pitch>static_cast<uint64_t>(kMaxCaptureBytes)/info.height) return "capture_size_limit";
        return nullptr;
    }

    void DebugCaptureQueue::UnregisterTarget(uint64_t target_id)
    {
        bool buffer_removed=false;
        {
            QueueState &queue=CaptureQueueState();
            hgl::MutexLock lock(&queue.lock);
            for(Target &target:queue.targets)
                if(target.id==target_id && target_id)
                {
                    if(target.source==Source::Buffer)
                    {
                        if(target.buffer)
                            target.buffer->debug_capture_id=0;
                        buffer_removed=true;
                    }
                    target=Target{};
                }
            for(uint32_t i=0;i<kMaxRequests;++i)
            {
                Result &result=queue.requests[i];
                if(result.target_id!=target_id) continue;
                if(result.state==State::Queued)
                {
                    result.state=State::Cancelled;
                    result.error="target_destroyed";
                    if(result.is_group)
                    {
                        queue.groups[i].state=State::Cancelled;
                        queue.groups[i].error="target_destroyed";
                    }
                }
                else if(result.state==State::Empty)
                    queue.groups[i]=GroupResult{};
            }
        }
        // 锁外通知快照模块：未录制的旧代次成员立即失败，已录制的保留冻结身份
        if(buffer_removed)
            DebugSnapshotQueue::OnResourceChanged(target_id);
    }

    AnsiString DebugCaptureQueue::GetTargetsJSON()
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        AnsiString json="{\"valid\":true,\"targets\":[";
        bool first=true;
        for(const Target &target:queue.targets)
            if(target.id && target.source!=Source::Buffer)
            {
                if(!first) json+=",";
                first=false;
                json+="{\"target_id\":";
                json+=AnsiString::numberOf(target.id);
                json+=",\"name\":";
                AppendJSONString(json,target.name.c_str());
                json+=",\"source\":\"";
                json+=target.source==Source::DebugView?"debug_view":
                      target.source==Source::Offscreen?"offscreen":"swapchain";
                json+="\",\"kind\":\"";
                json+=target.source==Source::Swapchain?"swapchain":"offscreen";
                if(target.source==Source::Offscreen && !target.color && !target.depth)
                    json+="\",\"availability\":\"unavailable";
                json+="\",\"attachments\":[";
                if(target.color) json+="\"color\"";
                if(target.color && target.depth) json+=",";
                if(target.depth) json+="\"depth\"";
                if(target.color && target.depth) json+=",\"color_depth\"";
                json+="]";
                // 逐附件真值一旦声明就报告（批次 F：DebugView 等自持 id 的宿主同样可被发现）；
                // 未声明过的离屏目标沿用旧口径，避免既有消费者丢字段。
                if(target.details_set || target.source==Source::Offscreen)
                {
                    json+=",\"color_attachment_count\":";
                    json+=AnsiString::numberOf(target.color_count);
                    json+=",\"generation\":";
                    json+=AnsiString::numberOf(target.generation);
                    json+=",\"attachment_details\":[";
                    bool first_attachment=true;
                    // 逐个附件如实报告「存在/可搬运/格式可解释/尺寸」，可用性不再由数量推断。
                    for(uint32_t i=0;i<target.color_count && i<kMaxColorAttachments;++i)
                    {
                        if(!first_attachment) json+=",";
                        first_attachment=false;
                        const AttachmentInfo &info=target.attachments[i];
                        json+="{\"attachment\":\"color\",\"index\":";
                        json+=AnsiString::numberOf(i);
                        json+=",\"vk_format\":";
                        json+=AnsiString::numberOf(static_cast<int>(info.registered?info.format:target.color_formats[i]));
                        const bool available=info.registered && info.transfer_src && info.format_supported
                                          && info.width && info.height;
                        json+=",\"available\":";
                        json+=available?"true":"false";
                        json+=",\"exists\":";
                        json+=info.registered?"true":"false";
                        json+=",\"transfer_src\":";
                        json+=info.transfer_src?"true":"false";
                        json+=",\"format_supported\":";
                        json+=info.format_supported?"true":"false";
                        json+=",\"width\":"+AnsiString::numberOf(info.width);
                        json+=",\"height\":"+AnsiString::numberOf(info.height);
                        json+=",\"image_serial\":"+AnsiString::numberOf(info.image_serial);
                        if(!available)
                        {
                            json+=",\"reason\":\"";
                            json+=info.unavailable_reason?info.unavailable_reason
                                :(info.registered?"attachment_unavailable":"color_attachment_missing");
                            json+="\"";
                        }
                        json+="}";
                    }
                    {
                        const AttachmentInfo &info=target.attachments[kMaxColorAttachments];
                        const VkFormat format=info.registered?info.format:target.depth_format;
                        if(format!=VK_FORMAT_UNDEFINED)
                        {
                            if(!first_attachment) json+=",";
                            const bool available=info.registered && info.transfer_src && info.format_supported
                                              && info.width && info.height;
                            json+="{\"attachment\":\"depth\",\"vk_format\":";
                            json+=AnsiString::numberOf(static_cast<int>(format));
                            json+=",\"available\":";
                            json+=available?"true":"false";
                            json+=",\"exists\":true";
                            json+=",\"transfer_src\":";
                            json+=info.transfer_src?"true":"false";
                            json+=",\"format_supported\":";
                            json+=info.format_supported?"true":"false";
                            json+=",\"width\":"+AnsiString::numberOf(info.width);
                            json+=",\"height\":"+AnsiString::numberOf(info.height);
                            json+=",\"image_serial\":"+AnsiString::numberOf(info.image_serial);
                            if(!available)
                            {
                                json+=",\"reason\":\"";
                                json+=info.unavailable_reason?info.unavailable_reason:"depth_attachment_missing";
                                json+="\"";
                            }
                            json+="}";
                        }
                    }
                    json+="]";
                }
                json+="}";
            }
        json+="]}";
        return json;
    }

    uint64_t DebugCaptureQueue::Request(uint64_t target_id,Attachment attachment,const char **error,
                                        uint32_t timeout_ms)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        Expire(queue);
        if(error) *error=nullptr;
        if(!timeout_ms || timeout_ms>kMaxQueueTimeoutMs)
        {
            if(error) *error="invalid_timeout";
            return 0;
        }
        if(attachment!=Attachment::Color && attachment!=Attachment::Depth
           && attachment!=Attachment::ColorDepth)
        {
            if(error) *error="unsupported_attachment";
            return 0;
        }
        const Target *target=FindTarget(queue,target_id);
        if(!target)
        {
            if(error) *error="unknown_target";
            return 0;
        }
        // 目标已登记逐附件真值时按真值判定（存在≠可捕获，且逐个说明原因）；
        // 未登记时沿用旧的可用性位判定，避免影响既有交换链/调试视图路径。
        if(target->details_set)
        {
            const bool wants_color=attachment==Attachment::Color||attachment==Attachment::ColorDepth;
            const bool wants_depth=attachment==Attachment::Depth||attachment==Attachment::ColorDepth;
            const char *reason=wants_color?AttachmentRejection(*target,0,true):nullptr;
            if(!reason && wants_depth) reason=AttachmentRejection(*target,kMaxColorAttachments,false);
            if(reason)
            {
                if(error) *error=reason;
                return 0;
            }
        }
        else if((attachment==Attachment::Color && !target->color)
           || (attachment==Attachment::Depth && !target->depth)
           || (attachment==Attachment::ColorDepth && (!target->color || !target->depth)))
        {
            if(error) *error="attachment_unavailable";
            return 0;
        }
        if(!queue.next_request)
        {
            if(error) *error="request_id_exhausted";
            return 0;
        }
        for(Result &result:queue.requests)
            if(result.state==State::Empty)
            {
                result=Result{};
                result.request_id=queue.next_request++;
                result.target_id=target_id;
                result.attachment=attachment;
                result.state=State::Queued;
                result.expires_at_ms=hgl::GetUptimeMs()+timeout_ms;
                result.target_generation=target->generation;
                result.attachment_index=0;
                // 事务身份在排队时就冻结，之后不再改写（D1）。
                result.source_world_id=target->frame_source.world_id;
                result.source_frame_serial=target->frame_source.frame_serial;
                result.submission_serial=target->submission_serial;
                return result.request_id;
            }
        if(error) *error="queue_full";
        return 0;
    }

    uint64_t DebugCaptureQueue::RequestGroup(uint64_t target_id,const uint32_t *color_indices,
                                             uint32_t color_count,bool want_depth,const char **error,
                                             uint32_t timeout_ms)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        Expire(queue);
        if(error) *error=nullptr;
        if(!timeout_ms || timeout_ms>kMaxQueueTimeoutMs)
        {
            if(error) *error="invalid_timeout";
            return 0;
        }
        if(!color_indices && color_count)
        {
            if(error) *error="invalid_attachment_list";
            return 0;
        }
        if(!color_count && !want_depth)
        {
            if(error) *error="empty_group";
            return 0;
        }
        if(color_count>kMaxColorAttachments || color_count+(want_depth?1u:0u)>kMaxGroupMembers)
        {
            if(error) *error="too_many_attachments";
            return 0;
        }
        const Target *target=FindTarget(queue,target_id);
        if(!target)
        {
            if(error) *error="unknown_target";
            return 0;
        }
        if(!target->details_set)
        {
            if(error) *error="attachment_capability_undeclared";
            return 0;
        }
        uint32_t slots[kMaxGroupMembers];
        uint32_t slot_count=0;
        uint64_t total_bytes=0;
        for(uint32_t i=0;i<color_count;++i)
        {
            const uint32_t index=color_indices[i];
            if(index>=kMaxColorAttachments || index>=target->color_count)
            {
                if(error) *error="attachment_out_of_range";
                return 0;
            }
            for(uint32_t j=0;j<slot_count;++j)
                if(slots[j]==index)
                {
                    if(error) *error="duplicate_attachment";
                    return 0;
                }
            const char *reason=AttachmentRejection(*target,index,true);
            if(reason)
            {
                if(error) *error=reason;
                return 0;
            }
            slots[slot_count++]=index;
            const AttachmentInfo &info=target->attachments[index];
            const uint64_t pitch=info.row_pitch
                ?info.row_pitch
                :static_cast<uint64_t>(info.width)*FormatPixelSize(info.format,true);
            // 逐项累加并含 256 字节对齐间隙，任何一步越界立即拒绝（乘法前先除）。
            if(pitch && info.height>(kMaxGroupBytes+255)/pitch)
            {
                if(error) *error="capture_size_limit";
                return 0;
            }
            total_bytes+=(pitch*info.height+255)/256*256;
            if(total_bytes>kMaxGroupBytes)
            {
                if(error) *error="capture_size_limit";
                return 0;
            }
        }
        if(want_depth)
        {
            const char *reason=AttachmentRejection(*target,kMaxColorAttachments,false);
            if(reason)
            {
                if(error) *error=reason;
                return 0;
            }
            const AttachmentInfo &info=target->attachments[kMaxColorAttachments];
            const uint64_t pitch=info.row_pitch
                ?info.row_pitch
                :static_cast<uint64_t>(info.width)*FormatPixelSize(info.format,false);
            if(pitch && info.height>(kMaxGroupBytes+255)/pitch)
            {
                if(error) *error="capture_size_limit";
                return 0;
            }
            total_bytes+=(pitch*info.height+255)/256*256;
            if(total_bytes>kMaxGroupBytes)
            {
                if(error) *error="capture_size_limit";
                return 0;
            }
            slots[slot_count++]=kMaxColorAttachments;
        }
        uint32_t in_flight=0;
        for(const Result &result:queue.requests)
            if(result.state==State::Queued && result.is_group) ++in_flight;
        if(in_flight>=kMaxQueuedGroups)
        {
            if(error) *error="group_budget_exceeded";
            return 0;
        }
        if(!queue.next_request)
        {
            if(error) *error="request_id_exhausted";
            return 0;
        }
        for(uint32_t i=0;i<kMaxRequests;++i)
        {
            Result &result=queue.requests[i];
            if(result.state!=State::Empty) continue;
            result=Result{};
            GroupResult &group=queue.groups[i];
            group=GroupResult{};
            result.request_id=queue.next_request++;
            result.target_id=target_id;
            result.attachment=Attachment::ColorDepth;
            result.state=State::Queued;
            result.is_group=true;
            result.expires_at_ms=hgl::GetUptimeMs()+timeout_ms;
            result.target_generation=target->generation;
            result.source_world_id=target->frame_source.world_id;
            result.source_frame_serial=target->frame_source.frame_serial;
            result.submission_serial=target->submission_serial;
            group.request_id=result.request_id;
            group.target_id=target_id;
            group.target_generation=target->generation;
            group.frame_id=target->frame_id;
            group.source_world_id=result.source_world_id;
            group.source_frame_serial=result.source_frame_serial;
            group.submission_serial=result.submission_serial;
            group.state=State::Queued;
            group.member_count=slot_count;
            for(uint32_t m=0;m<slot_count;++m)
            {
                GroupMember &member=group.members[m];
                member.index=slots[m]<kMaxColorAttachments?slots[m]:0;
                member.attachment=slots[m]==kMaxColorAttachments?Attachment::Depth:Attachment::Color;
            }
            return result.request_id;
        }
        if(error) *error="queue_full";
        return 0;
    }

    bool DebugCaptureQueue::GetResult(uint64_t request_id,Result &out)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        Expire(queue);
        for(const Result &result:queue.requests)
            if(result.state!=State::Empty && result.request_id==request_id)
            {
                out=result;
                return true;
            }
        return false;
    }

    bool DebugCaptureQueue::GetGroupResult(uint64_t request_id,GroupResult &out)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        Expire(queue);
        for(uint32_t i=0;i<kMaxRequests;++i)
        {
            const Result &result=queue.requests[i];
            if(result.state==State::Empty || result.request_id!=request_id) continue;
            if(!result.is_group) return false;
            out=queue.groups[i];
            return true;
        }
        return false;
    }

    bool DebugCaptureQueue::Cancel(uint64_t request_id)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        Expire(queue);
        for(uint32_t i=0;i<kMaxRequests;++i)
        {
            Result &result=queue.requests[i];
            if(result.request_id!=request_id || result.state!=State::Queued) continue;
            result.state=State::Cancelled;
            result.error="cancelled_by_client";
            if(result.is_group)
            {
                queue.groups[i].state=State::Cancelled;
                queue.groups[i].error="cancelled_by_client";
            }
            return true;
        }
        return false;
    }

    bool DebugCaptureQueue::Release(uint64_t request_id)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        Expire(queue);
        for(uint32_t i=0;i<kMaxRequests;++i)
        {
            Result &result=queue.requests[i];
            if(result.request_id!=request_id) continue;
            if(result.state!=State::Succeeded && result.state!=State::Failed
               && result.state!=State::Cancelled) return false;
            result=Result{};
            queue.groups[i]=GroupResult{};
            return true;
        }
        return false;
    }

    bool DebugCaptureQueue::HasQueued(uint64_t target_id)
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        Expire(queue);
        for(const Result &result:queue.requests)
            if(target_id && result.target_id==target_id && result.state==State::Queued)
                return true;
        return false;
    }

    AnsiString DebugCaptureQueue::GetResultJSON(uint64_t request_id)
    {
        Result result;
        if(!GetResult(request_id,result))
            return AnsiString("{\"valid\":false,\"error\":\"unknown_request\"}");
        AnsiString json="{\"valid\":";
        json+=(result.state==State::Failed || result.state==State::Cancelled)?"false":"true";
        json+=",\"request_id\":";
        json+=AnsiString::numberOf(result.request_id);
        json+=",\"target_id\":";
        json+=AnsiString::numberOf(result.target_id);
        if(result.attachment==Attachment::Buffer)
        {
            json+=",\"resource_id\":";
            json+=AnsiString::numberOf(result.target_id);
            json+=",\"source_world_id\":";
            json+=AnsiString::numberOf(result.source_world_id);
            json+=",\"source_frame_serial\":";
            json+=AnsiString::numberOf(result.source_frame_serial);
            json+=",\"resource_generation\":";
            json+=AnsiString::numberOf(result.buffer_generation);
            json+=",\"offset\":";
            json+=AnsiString::numberOf(result.buffer_offset);
            if(result.buffer_width && result.buffer_height)
            {
                json+=",\"width\":";
                json+=AnsiString::numberOf(result.buffer_width);
                json+=",\"height\":";
                json+=AnsiString::numberOf(result.buffer_height);
            }
            if(result.buffer_mip_count)
            {
                json+=",\"mip_count\":";
                json+=AnsiString::numberOf(result.buffer_mip_count);
                json+=",\"data_format\":\"r32f_ssbo\"";
                json+=",\"layout\":\"ceil_half_mip_chain\"";
                json+=",\"reversed_z\":";
                json+=result.buffer_reversed_z?"true":"false";
            }
        }
        json+=",\"state\":\"";
        json+=StateName(result.state);
        // 「已提交」与「已完成」必须可区分：queued/capturing 只说明事务已入队，
        // 尚未有 GPU 侧结论；terminal 之后才有可发布的数据。
        json+="\",\"completed\":";
        json+=(result.state==State::Succeeded||result.state==State::Failed
               ||result.state==State::Cancelled)?"true":"false";
        json+=",\"attachment\":\"";
        json+=result.attachment==Attachment::Color?"color"
             :result.attachment==Attachment::Depth?"depth"
             :result.attachment==Attachment::Buffer?"buffer":"color_depth";
        json+="\",\"frame_id\":";
        json+=AnsiString::numberOf(result.frame_id);
        if(result.source!=Source::Buffer)
        {
            json+=",\"source_world_id\":";
            json+=AnsiString::numberOf(result.source_world_id);
            json+=",\"source_frame_serial\":";
            json+=AnsiString::numberOf(result.source_frame_serial);
        }
        json+=",\"width\":";
        json+=AnsiString::numberOf(result.width);
        json+=",\"height\":";
        json+=AnsiString::numberOf(result.height);
        json+=",\"pixel_size\":";
        json+=AnsiString::numberOf(result.pixel_size);
        json+=",\"row_pitch\":";
        json+=AnsiString::numberOf(result.row_pitch);
        json+=",\"format\":";
        json+=AnsiString::numberOf(static_cast<int>(result.format));
        json+=",\"bytes\":";
        json+=AnsiString::numberOf(result.byte_count);
        json+=",\"dump_path\":";
        AppendJSONString(json,result.path);
        json+=",\"metadata_path\":";
        AppendJSONString(json,result.metadata_path);
        json+=",\"target_generation\":";
        json+=AnsiString::numberOf(result.target_generation);
        // 提交序号与附件下标：同帧相关性（same-frame correlation）的唯一依据
        json+=",\"submission_serial\":";
        json+=AnsiString::numberOf(result.submission_serial);
        if(result.attachment==Attachment::ColorDepth || result.is_group)
        {
            json+=",\"attachment_index\":";
            json+=AnsiString::numberOf(result.attachment_index);
        }
        // 组标识与成员清单、组清单里的 capture_group_id 同源（同一个不带扩展名的 group_base），
        // 让消费者一次 get_capture_status 就能定址到组，不必再从 manifest_path 反推。
        if(result.grouped && result.group_id[0])
        {
            json+=",\"capture_group_id\":";
            AppendJSONString(json,result.group_id);
        }
        if(result.is_group)
        {
            GroupResult group;
            if(GetGroupResult(request_id,group))
            {
                json+=",\"group\":{\"schema\":\"";
                json+=kGroupSchema;
                json+="\",\"manifest_path\":";
                AppendJSONString(json,group.manifest_path);
                json+=",\"member_count\":";
                json+=AnsiString::numberOf(group.member_count);
                json+=",\"members\":[";
                for(uint32_t m=0;m<group.member_count;++m)
                {
                    const GroupMember &member=group.members[m];
                    if(m) json+=",";
                    json+="{\"attachment\":\"";
                    json+=member.attachment==Attachment::Depth?"depth":"color";
                    json+="\",\"index\":";
                    json+=AnsiString::numberOf(member.index);
                    json+=",\"published\":";
                    json+=member.published?"true":"false";
                    json+=",\"dump_path\":";
                    AppendJSONString(json,member.path);
                    json+=",\"metadata_path\":";
                    AppendJSONString(json,member.metadata_path);
                    if(member.error)
                    {
                        json+=",\"error\":\"";
                        json+=member.error.c_str();
                        json+="\"";
                    }
                    json+="}";
                }
                json+="]}";
            }
        }
        if(result.attachment==Attachment::ColorDepth && result.state==State::Succeeded && !result.is_group)
        {
            json+=",\"captures\":[{\"attachment\":\"color\",\"dump_path\":";
            AppendJSONString(json,result.path);
            json+=",\"metadata_path\":";
            AppendJSONString(json,result.metadata_path);
            json+="},{\"attachment\":\"depth\",\"dump_path\":";
            AppendJSONString(json,result.depth.path);
            json+=",\"metadata_path\":";
            AppendJSONString(json,result.depth.metadata_path);
            json+="}]";
        }
        if(result.error)
        {
            json+=",\"error\":\"";
            json+=result.error.c_str();
            json+="\"";
        }
        json+="}";
        return json;
    }

    AnsiString DebugCaptureQueue::GetGroupJSON(uint64_t request_id)
    {
        GroupResult group;
        if(!GetGroupResult(request_id,group))
            return AnsiString("{\"valid\":false,\"error\":\"unknown_group\"}");
        AnsiString json="{\"valid\":true,\"schema\":\"";
        json+=kGroupSchema;
        json+="\",\"request_id\":";
        json+=AnsiString::numberOf(group.request_id);
        json+=",\"target_id\":";
        json+=AnsiString::numberOf(group.target_id);
        json+=",\"target_generation\":";
        json+=AnsiString::numberOf(group.target_generation);
        json+=",\"frame_id\":";
        json+=AnsiString::numberOf(group.frame_id);
        json+=",\"source_world_id\":";
        json+=AnsiString::numberOf(group.source_world_id);
        json+=",\"source_frame_serial\":";
        json+=AnsiString::numberOf(group.source_frame_serial);
        json+=",\"submission_serial\":";
        json+=AnsiString::numberOf(group.submission_serial);
        json+=",\"state\":\"";
        json+=StateName(group.state);
        // 与单附件结果同口径：queued/capturing 只表示事务已提交，不代表已完成
        json+="\",\"completed\":";
        json+=(group.state==State::Succeeded||group.state==State::Failed
               ||group.state==State::Cancelled)?"true":"false";
        json+=",\"member_count\":";
        json+=AnsiString::numberOf(group.member_count);
        json+=",\"manifest_path\":";
        AppendJSONString(json,group.manifest_path);
        json+=",\"members\":[";
        for(uint32_t m=0;m<group.member_count;++m)
        {
            const GroupMember &member=group.members[m];
            if(m) json+=",";
            json+="{\"attachment\":\"";
            json+=member.attachment==Attachment::Depth?"depth":"color";
            json+="\",\"index\":";
            json+=AnsiString::numberOf(member.index);
            json+=",\"published\":";
            json+=member.published?"true":"false";
            json+=",\"dump_path\":";
            AppendJSONString(json,member.path);
            json+=",\"metadata_path\":";
            AppendJSONString(json,member.metadata_path);
            if(member.error)
            {
                json+=",\"error\":\"";
                json+=member.error.c_str();
                json+="\"";
            }
            json+="}";
        }
        json+="]";
        if(group.error)
        {
            json+=",\"error\":\"";
            json+=group.error.c_str();
            json+="\"";
        }
        json+="}";
        return json;
    }

    void DebugCaptureQueue::Process(IRenderTarget *target,uint64_t target_id,uint64_t frame_id)
    {
        if(!target || !target_id) return;
        // 上一帧超时让位的读回资源在这里回收：仍在渲染线程、且不在任何锁内。
        RetirePendingReadbacks();
        for(;;)
        {
            Result result;
            GroupResult group;
            GroupPlan plan;
            bool has_group=false;
            {
                QueueState &queue=CaptureQueueState();
                hgl::MutexLock lock(&queue.lock);
                Expire(queue);
                const Target *registered=FindTarget(queue,target_id);
                if(!registered)
                {
                    for(uint32_t i=0;i<kMaxRequests;++i)
                    {
                        Result &entry=queue.requests[i];
                        if(entry.state!=State::Queued || entry.target_id!=target_id) continue;
                        entry.state=State::Failed;
                        entry.error="target_destroyed";
                        if(entry.is_group)
                        {
                            queue.groups[i].state=State::Failed;
                            queue.groups[i].error="target_destroyed";
                        }
                    }
                    return;
                }
                if(registered->bound_target && registered->bound_target!=target)
                {
                    for(uint32_t i=0;i<kMaxRequests;++i)
                    {
                        Result &entry=queue.requests[i];
                        if(entry.state!=State::Queued || entry.target_id!=target_id) continue;
                        entry.state=State::Failed;
                        entry.error="target_mismatch";
                        if(entry.is_group)
                        {
                            queue.groups[i].state=State::Failed;
                            queue.groups[i].error="target_mismatch";
                        }
                    }
                    return;
                }
                for(uint32_t i=0;i<kMaxRequests;++i)
                {
                    Result &entry=queue.requests[i];
                    if(entry.state!=State::Queued || entry.target_id!=target_id) continue;
                    entry.state=State::Capturing;
                    result=entry;
                    result.source=registered->source;
                    // 提交点/帧号以真正执行捕获的这次帧提交为准（请求可能早于本帧就已排队）
                    result.submission_serial=registered->submission_serial;
                    // 帧身份用该目标本帧冻结的来源；两个 world 交错时不会互相盖戳
                    result.source_world_id=registered->frame_source.valid
                        ?registered->frame_source.world_id:queue.frame_source_world;
                    result.source_frame_serial=registered->frame_source.valid
                        ?registered->frame_source.frame_serial:queue.frame_source_serial;
                    if(registered->frame_id==frame_id)
                    {
                        result.camera=registered->camera;
                        result.debug_mode=registered->debug_mode;
                        result.clear_depth_valid=registered->clear_depth_valid;
                        result.clear_depth=registered->clear_depth;
                    }
                    if(result.is_group)
                    {
                        has_group=true;
                        group=queue.groups[i];
                        group.state=State::Capturing;
                        group.frame_id=frame_id;
                        group.submission_serial=registered->submission_serial;
                        plan.generation=registered->generation;
                        plan.count=group.member_count<=kMaxGroupMembers?group.member_count:0;
                        for(uint32_t m=0;m<group.member_count && m<kMaxGroupMembers;++m)
                        {
                            const uint32_t slot=group.members[m].attachment==Attachment::Depth
                                ?kMaxColorAttachments:group.members[m].index;
                            const AttachmentInfo &info=registered->attachments[slot];
                            GroupPlanEntry &item=plan.entries[m];
                            item.attachment=group.members[m].attachment;
                            item.index=group.members[m].index;
                            item.image=info.image;
                            item.format=info.format;
                            item.width=info.width;
                            item.height=info.height;
                        }
                    }
                    break;
                }
            }
            if(!result.request_id) return;
            result.frame_id=frame_id;
            RecordDevice(result,target->GetDevice());
            if(result.camera.valid && !CameraFinite(result.camera))
                result.camera.valid=false;
            if(result.is_group)
            {
                ProcessGroup(target,plan,result,group);
            }
            else if(result.attachment==Attachment::ColorDepth)
            {
                Result color=result;
                color.attachment=Attachment::Color;
                color.grouped=true;
                if(!CaptureAttachment(target,color))
                {
                    result.state=State::Failed;
                    result.error=color.error;
                }
                else
                {
                    Result depth=result;
                    depth.attachment=Attachment::Depth;
                    depth.grouped=true;
                    ::memcpy(depth.group_id,color.group_id,sizeof(color.group_id));
                    if(!CaptureAttachment(target,depth))
                    {
                        RemoveCapture(color);
                        result.state=State::Failed;
                        result.error=depth.error;
                    }
                    else
                    {
                        result=color;
                        result.attachment=Attachment::ColorDepth;
                        ::memcpy(result.depth.path,depth.path,sizeof(depth.path));
                        ::memcpy(result.depth.metadata_path,depth.metadata_path,sizeof(depth.metadata_path));
                    }
                }

            }
            else CaptureAttachment(target,result);
            if(result.error)
                MLogErrorF(Vulkan,"[DebugCapture] Request {} failed: {}",
                          static_cast<unsigned long long>(result.request_id),result.error.c_str());
            QueueState &queue=CaptureQueueState();
            hgl::MutexLock lock(&queue.lock);
            for(uint32_t i=0;i<kMaxRequests;++i)
                if(queue.requests[i].request_id==result.request_id
                   && queue.requests[i].state==State::Capturing)
                {
                    queue.requests[i]=result;
                    if(has_group) queue.groups[i]=group;
                    break;
                }
        }
    }

    void DebugCaptureQueue::ProcessBuffer(uint64_t resource_id,Buffer *buffer,uint64_t frame_id,
                                          VkQueue submitted_queue,bool submission_succeeded,
                                          uint64_t source_world_id,uint64_t source_frame_serial)
    {
        Device *device=buffer && buffer->GetVkDevice()
            ?Device::FromDevice(buffer->GetVkDevice()):nullptr;
        const char *failure=nullptr;
        Result pending[kMaxRequests];
        uint32_t pending_count=0;
        {
            QueueState &queue=CaptureQueueState();
            hgl::MutexLock lock(&queue.lock);
            Expire(queue);
            Target *target=nullptr;
            for(Target &entry:queue.targets)
                if(entry.id==resource_id && resource_id && entry.source==Source::Buffer)
                    target=&entry;
            if(!target) return;
            const BufferUsageFlags required =
                BufferUsageFlagBits::eStorageBuffer | BufferUsageFlagBits::eTransferSrc;
            if(!submission_succeeded) failure="submission_failed";
            else if(!buffer || target->buffer!=buffer) failure="resource_mismatch";
            else if(!device || submitted_queue!=device->GetGraphicsQueue()) failure="queue_unavailable";
            else if(!frame_id || frame_id<=target->frame_id) failure="frame_unavailable";
            else if(!buffer->GetBuffer() || buffer->GetBufferSize()!=target->buffer_size
                    || buffer->GetUsage()!=target->buffer_usage
                    || !target->buffer_usage.Has(required)) failure="buffer_unavailable";
            if(failure)
            {
                for(Result &result:queue.requests)
                    if(result.target_id==resource_id && result.state==State::Queued)
                    {
                        result.state=State::Failed;
                        result.error=failure;
                    }
                return;
            }
            target->frame_id=frame_id;
            for(Result &entry:queue.requests)
                if(entry.target_id==resource_id && entry.state==State::Queued)
                {
                    entry.state=State::Capturing;
                    entry.source_world_id=source_world_id;
                    entry.source_frame_serial=source_frame_serial;
                    entry.buffer_generation=target->buffer_generation;
                    entry.buffer_width=target->buffer_width;
                    entry.buffer_height=target->buffer_height;
                    entry.buffer_mip_count=target->buffer_mip_count;
                    entry.buffer_reversed_z=target->buffer_reversed_z;
                    pending[pending_count++]=entry;
                }
        }
        for(uint32_t i=0;i<pending_count;++i)
        {
            Result result=pending[i];
            result.frame_id=frame_id;
            ValueArray<uint8_t> bytes;
            bytes.Resize(static_cast<int>(result.byte_count));
            if(!ReadbackBuffer(device,buffer->GetBuffer(),result.buffer_offset,result.byte_count,bytes.GetData()))
            {
                result.state=State::Failed;
                result.error="readback_failed";
            }
            else if(!Save(result,bytes))
            {
                result.state=State::Failed;
                result.error="write_failed";
            }
            else
            {
                result.state=State::Succeeded;
                result.error=nullptr;
            }
            if(result.error)
                MLogErrorF(Vulkan,"[DebugCapture] Buffer request {} failed: {}",
                          static_cast<unsigned long long>(result.request_id),result.error.c_str());
            QueueState &queue=CaptureQueueState();
            hgl::MutexLock lock(&queue.lock);
            for(Result &entry:queue.requests)
                if(entry.request_id==result.request_id && entry.state==State::Capturing)
                {
                    entry=result;
                    break;
                }
        }
    }


    void DebugCaptureQueue::FailQueued(uint64_t target_id,const char *error,const char *detail)
    {
        if(!error) error="unknown_error";
        char formatted[CaptureErrorText::kCapacity]{};
        const char *message=error;
        if(detail && detail[0])
        {
            snprintf(formatted,sizeof(formatted),"%s:%s",error,detail);
            message=formatted;
        }

        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(uint32_t i=0;i<kMaxRequests;++i)
        {
            Result &result=queue.requests[i];
            if(result.target_id!=target_id || result.state!=State::Queued) continue;
            result.state=State::Failed;
            result.error=message;
            if(result.is_group)
            {
                queue.groups[i].state=State::Failed;
                queue.groups[i].error=message;
            }
        }
    }

    void DebugCaptureQueue::ResetAllTargets()
    {
        QueueState &queue=CaptureQueueState();
        hgl::MutexLock lock(&queue.lock);
        for(Target &target:queue.targets)
            target=Target{};
        // 复位即彻底回收：目标销毁后这些事务再也不可能被 GPU 侧执行，
        // 只标记取消会让客户端不再轮询的槽位永久占用配额，最终把队列卡死。
        for(uint32_t i=0;i<kMaxRequests;++i)
        {
            queue.requests[i]=Result{};
            queue.groups[i]=GroupResult{};
        }
    }
}
