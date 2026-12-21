#include<hgl/scene/assets/TextureArraySpec.h>
#include<hgl/scene/assets/TextureArrayAssetData.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/vulkan/assets/TextureArrayLayout.h>
#include<hgl/asset/generated/TextureArraySerialize.gen.h>
#include<hgl/asset/AssetID.h>
#include<hgl/asset/AssetURI.h>
#include<hgl/serialize/FlatCodec.h>

#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Path.h>
#include<hgl/scene/assets/TextureURI.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/serialize/TomlCodec.h>
#include<hgl/serialize/Value.h>
#include<hgl/type/Smart.h>
#include<hgl/utf.h>

#include<climits>

namespace hgl::scene
{
    namespace
    {
        /// `U8String`（TOML 字符串）→ `AnsiString`（内部标识符）
        AnsiString ToAnsi(const U8String &text)
        {
            if(text.IsEmpty())
                return AnsiString();

            return AnsiString(reinterpret_cast<const char *>(text.c_str()),text.Length());
        }

        AnsiString MakeField(const char *head,int index)
        {
            AnsiString field(head);

            field+="[";
            field+=AnsiString::numberOf(static_cast<uint>(index));
            field+="]";

            return field;
        }

        AnsiString MakeField(const char *head,int index,const char *tail)
        {
            AnsiString field=MakeField(head,index);

            field+=".";
            field+=tail;

            return field;
        }

        bool ReadWholeFile(const OSString &path,AutoDeleteArray<uint8> &out_buffer,int64 &out_size)
        {
            out_size=0;

            hgl::io::OpenFileInputStream opener(path);

            if(!opener)
                return(false);

            const int64 size=opener->GetSize();

            if(size<=0||size>INT_MAX)
                return(false);

            if(!out_buffer.alloc(static_cast<size_t>(size)+1))
                return(false);

            if(opener->Read(out_buffer.data(),size)!=size)
                return(false);

            out_buffer[static_cast<size_t>(size)]=0;
            out_size=size;

            return(true);
        }

        /// 层名缺省值：父目录名 + 文件名主干（`.../Concrete_Plain/baseColor.Tex2D` → `Concrete_Plain/baseColor`）。
        ///
        /// 带上父目录是因为同一份多层规约里各层往往**同名不同目录**（每个文件夹都是
        /// `baseColor` / `normal`），只用主干会立刻撞上"层名重复"。目录层级只是命名，
        /// 不参与查找，所以用 `/` 连接是安全的。
        AnsiString MakeLayerNameFromURI(const OSString &uri)
        {
            const TextureURI parsed=TextureURI::Parse(uri);

            if(!parsed.IsValid())
                return AnsiString();

            const OSString filename=hgl::filesystem::GetFilename(parsed.path);
            const OSString stem=hgl::filesystem::GetStem(filename);

            const OSString parent=hgl::filesystem::GetParentPath(parsed.path,false);

            /// `GetParentPath` 在没有分隔符时原样返回输入，靠长度判断是否真取到了父目录
            const OSString folder=(parent.Length()<parsed.path.Length())
                                    ? hgl::filesystem::GetLastPathComponent(parent)
                                    : OSString();

            if(folder.IsEmpty())
                return ToAnsi(ToU8String(stem));

            return ToAnsi(ToU8String(folder)) + "/" + ToAnsi(ToU8String(stem));
        }

        bool IsAllowedRootKey(const AnsiString &key)
        {
            return key==AnsiString("schema")
                || key==AnsiString("id")
                || key==AnsiString("name")
                || key==AnsiString("width")
                || key==AnsiString("height")
                || key==AnsiString("format")
                || key==AnsiString("mipmaps")
                || key==AnsiString("mip_policy")
                || key==AnsiString("layers");
        }

        bool IsAllowedLayerKey(const AnsiString &key)
        {
            return key==AnsiString("name")
                || key==AnsiString("uri")
                || key==AnsiString("guid")
                || key==AnsiString("content_hash");
        }

        bool Fail(TextureArraySpecParseError *out_error,
                  TextureArraySpecParseResult &result,
                  TextureArraySpecParseResult code,
                  const AnsiString &field,
                  const AnsiString &detail)
        {
            result=code;

            if(out_error)
            {
                out_error->field =field;
                out_error->detail=detail;
            }

            return(false);
        }
    }//namespace

    AnsiString TextureArraySpecParseError::Format() const
    {
        AnsiString text;

        if(line>0)
        {
            text+="line ";
            text+=AnsiString::numberOf(static_cast<uint>(line));
            text+=": ";
        }

        if(!field.IsEmpty())
        {
            text+=field;
            text+=": ";
        }

        text+=detail;

        return text;
    }

    const char *GetTextureArraySpecParseResultName(TextureArraySpecParseResult result)
    {
        switch(result)
        {
            case TextureArraySpecParseResult::OK:            return "ok";
            case TextureArraySpecParseResult::Skipped:       return "skipped";
            case TextureArraySpecParseResult::IoError:       return "io_error";
            case TextureArraySpecParseResult::InvalidValue:  return "invalid_value";
            case TextureArraySpecParseResult::UnknownKey:    return "unknown_key";
            default:                                        return "unknown";
        }
    }

    AnsiString MakeTextureArrayNameFromPath(const OSString &path)
    {
        OSString filename=hgl::filesystem::GetFilename(path);

        // 去掉两层扩展名（`.texarray.toml`）；`GetStem` 只砍最后一个 `.`，
        // 直接套用会留下 `.texarray`
        const OSString ext(kTextureArraySpecExtension);

        if(!filename.IsEmpty() && filename.EndsWithIgnoreCase(ext))
            filename=filename.SubString(0,filename.Length()-ext.Length());
        else
            filename=hgl::filesystem::GetStem(filename);

        return ToAnsi(ToU8String(filename));
    }

    OSString ResolveTextureArraySpecPath(const TextureURI &uri)
    {
        if(uri.IsArrayByName())
        {
            const OSString name=uri.GetArrayName();
            OSString physical;
            if(ResolveAssetPhysicalPath(OSString(kTextureArrayDefaultPack)+name,
                                        hgl::asset::AssetType::TextureArray,physical))
                return physical;

            return OSString(kTextureArrayDefaultDirectory)
                  +name
                  +kTextureArraySpecExtension;
        }

        const OSString pack_target=uri.GetArrayAssetTarget();
        if(!pack_target.IsEmpty())
        {
            OSString physical;
            if(ResolveAssetPhysicalPath(pack_target,hgl::asset::AssetType::TextureArray,physical))
                return physical;
            return OSString();
        }

        return uri.GetArraySpecPath();
    }

    bool LoadTextureArraySpec(const TextureURI &uri,
                              TextureArraySpec &out,
                              TextureArraySpecParseError *out_error)
    {
        out=TextureArraySpec{};
        if(out_error)
            *out_error=TextureArraySpecParseError{};

        const OSString path=ResolveTextureArraySpecPath(uri);
        if(path.IsEmpty())
        {
            if(out_error) out_error->detail="数组资源无法解析到物理文件";
            return false;
        }

        if(!path.EndsWithIgnoreCase(OS_TEXT(".fb")))
            return ParseTextureArraySpecFile(path,out,out_error)==TextureArraySpecParseResult::OK;

        AutoDeleteArray<uint8> buffer;
        int64 size=0;
        if(!ReadWholeFile(path,buffer,size))
        {
            if(out_error) out_error->detail="数组发布文件读不出来";
            return false;
        }

        TextureArrayBakedData data;
        AnsiString decode_error;
        if(!hgl::serialize::fb::VerifyAndDecodeFlatBuffers(
               buffer.data(),static_cast<size_t>(size),data,nullptr,&decode_error))
        {
            if(out_error) out_error->detail=decode_error.IsEmpty()?AnsiString("FlatBuffers 校验失败"):decode_error;
            return false;
        }

        if(data.schema!=kTextureArraySpecSchema || data.id.IsEmpty())
        {
            if(out_error) out_error->detail="发布数组模式或身份非法";
            return false;
        }

        hgl::asset::AssetID decoded_id;
        if(!hgl::asset::AssetID::Parse(data.id,decoded_id))
        {
            if(out_error) out_error->detail="发布数组 ID 非法";
            return false;
        }

        const OSString pack_target=uri.GetArrayAssetTarget();
        const int id_mark=pack_target.FindString(OS_TEXT("):id:"));
        OSString pack_segment;
        if(id_mark>=0)
        {
            pack_segment=pack_target.SubString(0,id_mark+1);
            const OSString id_text=pack_target.SubString(id_mark+5);
            hgl::asset::AssetID requested_id;
            if(!hgl::asset::AssetID::Parse(ToAnsi(ToU8String(id_text)),requested_id)
               || requested_id!=decoded_id)
            {
                if(out_error) out_error->detail="发布数组 ID 与请求不符";
                return false;
            }
        }

        out.schema=data.schema;
        out.id=data.id;
        out.name=data.name;
        out.width=data.width;
        out.height=data.height;
        out.format=data.format;
        out.mipmaps=data.mipmaps;
        out.mip_policy=data.mip_policy;

        const int layer_count=data.layers.GetCount();
        if(layer_count<=0 || layer_count>kTextureArrayMaxLayers)
        {
            if(out_error) out_error->detail="发布数组层数非法";
            return false;
        }

        if(pack_segment.IsEmpty())
        {
            if(out_error) out_error->detail="发布数组必须经包身份引用，不能解析层 GUID";
            return false;
        }

        for(int i=0;i<layer_count;++i)
        {
            const TextureArrayBakedLayer *src=data.layers[i];
            hgl::asset::AssetID guid;
            if(!src || src->name.IsEmpty() || !hgl::asset::AssetID::Parse(src->guid,guid))
            {
                if(out_error) out_error->detail="发布数组层身份非法";
                return false;
            }

            TextureArrayLayerSpec layer;
            layer.name=src->name;
            layer.guid=src->guid;
            const U8String guid_u8(reinterpret_cast<const u8char *>(src->guid.c_str()),src->guid.Length());
            layer.uri=pack_segment+OS_TEXT(":id:")+ToOSString(guid_u8);
            out.layers.Add(new TextureArrayLayerSpec(layer));
        }

        TextureArrayLayout layout;
        AnsiString layout_error;
        if(!MakeTextureArrayLayout(out,layout,&layout_error))
        {
            if(out_error) out_error->detail=layout_error;
            return false;
        }
        return true;
    }

    bool ParseTextureArraySpecBytes(const TextureURI &uri,
                                    const void *data,
                                    int64 size,
                                    const bool is_flatbuffer,
                                    TextureArraySpec &out,
                                    TextureArraySpecParseError *out_error)
    {
        out=TextureArraySpec{};
        if(out_error)
            *out_error=TextureArraySpecParseError{};

        if(!data||size<=0)
        {
            if(out_error) out_error->detail="数组规约内容为空";
            return false;
        }

        if(!is_flatbuffer)
        {
            if(size>INT_MAX)
            {
                if(out_error) out_error->detail="数组规约过大";
                return false;
            }
            return ParseTextureArraySpecText(static_cast<const char *>(data),
                                             static_cast<int>(size),out,out_error)
                   ==TextureArraySpecParseResult::OK;
        }

        TextureArrayBakedData baked;
        AnsiString decode_error;
        if(!hgl::serialize::fb::VerifyAndDecodeFlatBuffers(
               static_cast<const uint8 *>(data),static_cast<size_t>(size),baked,nullptr,&decode_error))
        {
            if(out_error) out_error->detail=decode_error.IsEmpty()?AnsiString("FlatBuffers 校验失败"):decode_error;
            return false;
        }

        if(baked.schema!=kTextureArraySpecSchema || baked.id.IsEmpty())
        {
            if(out_error) out_error->detail="发布数组模式或身份非法";
            return false;
        }

        hgl::asset::AssetID decoded_id;
        if(!hgl::asset::AssetID::Parse(baked.id,decoded_id))
        {
            if(out_error) out_error->detail="发布数组 ID 非法";
            return false;
        }

        const OSString pack_target=uri.GetArrayAssetTarget();
        const int id_mark=pack_target.FindString(OS_TEXT("):id:"));
        OSString pack_segment;
        if(id_mark>=0)
        {
            pack_segment=pack_target.SubString(0,id_mark+1);
            const OSString id_text=pack_target.SubString(id_mark+5);
            hgl::asset::AssetID requested_id;
            if(!hgl::asset::AssetID::Parse(ToAnsi(ToU8String(id_text)),requested_id)
               || requested_id!=decoded_id)
            {
                if(out_error) out_error->detail="发布数组 ID 与请求不符";
                return false;
            }
        }

        out.schema=baked.schema;
        out.id=baked.id;
        out.name=baked.name;
        out.width=baked.width;
        out.height=baked.height;
        out.format=baked.format;
        out.mipmaps=baked.mipmaps;
        out.mip_policy=baked.mip_policy;

        const int layer_count=baked.layers.GetCount();
        if(layer_count<=0 || layer_count>kTextureArrayMaxLayers)
        {
            if(out_error) out_error->detail="发布数组层数非法";
            return false;
        }

        if(pack_segment.IsEmpty())
        {
            if(out_error) out_error->detail="发布数组必须经包身份引用，不能解析层 GUID";
            return false;
        }

        for(int i=0;i<layer_count;++i)
        {
            const TextureArrayBakedLayer *src=baked.layers[i];
            hgl::asset::AssetID guid;
            if(!src || src->name.IsEmpty() || !hgl::asset::AssetID::Parse(src->guid,guid))
            {
                if(out_error) out_error->detail="发布数组层身份非法";
                return false;
            }

            TextureArrayLayerSpec layer;
            layer.name=src->name;
            layer.guid=src->guid;
            const U8String guid_u8(reinterpret_cast<const u8char *>(src->guid.c_str()),src->guid.Length());
            layer.uri=pack_segment+OS_TEXT(":id:")+ToOSString(guid_u8);
            out.layers.Add(new TextureArrayLayerSpec(layer));
        }

        TextureArrayLayout layout;
        AnsiString layout_error;
        if(!MakeTextureArrayLayout(out,layout,&layout_error))
        {
            if(out_error) out_error->detail=layout_error;
            return false;
        }
        return true;
    }

    TextureArraySpecParseResult ParseTextureArraySpecText(const char *content,
                                                          const int content_size,
                                                          TextureArraySpec &out,
                                                          TextureArraySpecParseError *out_error)
    {
        out=TextureArraySpec{};

        if(out_error)
            *out_error=TextureArraySpecParseError{};

        if(!content||content_size<=0)
            return TextureArraySpecParseResult::Skipped;

        hgl::serialize::Value root;
        hgl::serialize::TomlParseError toml_error;

        if(!hgl::serialize::FromTomlText(content,static_cast<size_t>(content_size),root,&toml_error))
        {
            if(out_error)
            {
                out_error->line  =toml_error.line;
                out_error->detail=toml_error.detail.IsEmpty()?toml_error.title:toml_error.detail;
            }

            return TextureArraySpecParseResult::InvalidValue;
        }

        TextureArraySpecParseResult result=TextureArraySpecParseResult::OK;

        if(!root.IsTable())
        {
            Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                 AnsiString(),"根节点必须是表");
            return result;
        }

        // ── 严格键校验：未知键一律报错，避免拼错键名后静默走默认值 ──────────
        for(int i=0;i<root.GetFieldCount();i++)
        {
            const char *key=root.GetFieldName(i);

            if(!key)
                continue;

            const AnsiString key_name(key);

            if(!IsAllowedRootKey(key_name))
            {
                Fail(out_error,result,TextureArraySpecParseResult::UnknownKey,
                     key_name,"规约里没有这个键");
                return result;
            }
        }

        if (const hgl::serialize::Value *layers_node = root.FindFieldExact("layers"))
        {
            if (layers_node->IsArray())
            {
                for (int i = 0; i < layers_node->GetElementCount(); ++i)
                {
                    const hgl::serialize::Value *layer_node = layers_node->GetElement(i);
                    if (!layer_node || !layer_node->IsTable())
                        continue;

                    for (int k = 0; k < layer_node->GetFieldCount(); ++k)
                    {
                        const char *key = layer_node->GetFieldName(k);
                        if (!key)
                            continue;
                        const AnsiString key_name(key);
                        if (!IsAllowedLayerKey(key_name))
                        {
                            Fail(out_error,result,TextureArraySpecParseResult::UnknownKey,
                                 MakeField("layers",i,key_name.c_str()),"规约里没有这个键");
                            return result;
                        }
                    }
                }
            }
        }

        // ── schema ────────────────────────────────────────────────────────
        const hgl::serialize::Value *schema_node=root.FindFieldExact("schema");
        int64_t schema_value=0;

        if(!schema_node||!schema_node->GetInt(schema_value))
        {
            Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                 AnsiString("schema"),"必须存在且是整数");
            return result;
        }

        if(schema_value!=kTextureArraySpecSchema)
        {
            Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                 AnsiString("schema"),
                 AnsiString("版本不支持（本引擎只认 ")
                     +AnsiString::numberOf(static_cast<uint>(kTextureArraySpecSchema))
                     +"）");
            return result;
        }

        if(schema_value==kTextureArraySpecSchema)
        {
            TextureArraySourceData data;
            hgl::serialize::Archive archive;
            hgl::serialize::TomlParseError generated_error;

            if(!hgl::serialize::LoadFromTomlText(content,static_cast<size_t>(content_size),
                                                 data,&archive,&generated_error))
            {
                if(out_error)
                {
                    out_error->line  =generated_error.line;
                    out_error->detail=generated_error.Format();
                    if(out_error->detail.IsEmpty())
                        out_error->detail=AnsiString(archive.FailedPath())+": "+AnsiString(archive.ErrorMessage());
                }
                return TextureArraySpecParseResult::InvalidValue;
            }

            if(data.schema!=static_cast<uint32>(kTextureArraySpecSchema))
            {
                Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                     AnsiString("schema"),"必须是整数 2");
                return result;
            }

            if(data.name.IsEmpty())
            {
                Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                     AnsiString("name"),"必须是非空字符串");
                return result;
            }

            if(data.width==0 || data.height==0 || data.width>16384 || data.height>16384)
            {
                Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                     AnsiString("width/height"),"模式 2 必须显式声明 1..16384 的尺寸");
                return result;
            }

            if(data.format.IsEmpty())
            {
                Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                     AnsiString("format"),"模式 2 必须显式声明像素格式");
                return result;
            }

            uint32 max_dim=(data.width>data.height)?data.width:data.height;
            uint32 max_mips=1;

            while(max_dim>1){max_dim>>=1;++max_mips;}

            if(data.mipmaps<1 || data.mipmaps>max_mips)
            {
                Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                     AnsiString("mipmaps"),"模式 2 必须声明合法的具体 mip 级数");
                return result;
            }

            if(data.mip_policy!="source" && data.mip_policy!="generate")
            {
                Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                     AnsiString("mip_policy"),"必须是 source 或 generate");
                return result;
            }

            if(!data.id.IsEmpty())
            {
                hgl::asset::AssetID parsed_id;
                if(!hgl::asset::AssetID::Parse(data.id,parsed_id))
                {
                    Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                         AnsiString("id"),"不是合法的 AssetID");
                    return result;
                }
            }

            const int layer_count=data.layers.GetCount();
            if(layer_count<=0 || layer_count>kTextureArrayMaxLayers)
            {
                Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                     AnsiString("layers"),"层数必须在 1..64 之间");
                return result;
            }

            out.schema =kTextureArraySpecSchema;
            out.id     =data.id;
            out.name   =data.name;
            out.width  =data.width;
            out.height =data.height;
            out.format =data.format;
            out.mipmaps=data.mipmaps;
            out.mip_policy=data.mip_policy;

            for(int i=0;i<layer_count;++i)
            {
                const TextureArraySourceLayer *src=data.layers[i];
                if(!src)
                {
                    Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                         MakeField("layers",i),"层数据为空");
                    return result;
                }

                if(src->uri.IsEmpty())
                {
                    Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                         MakeField("layers",i,"uri"),"必须是非空字符串");
                    return result;
                }

                TextureArrayLayerSpec layer;
                layer.uri=ToOSString(ToU8String(src->uri));

                const TextureURI parsed=TextureURI::Parse(layer.uri);
                if(!parsed.IsValid() || parsed.IsRenderTarget() || parsed.IsTextureArray())
                {
                    Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                         MakeField("layers",i,"uri"),"数组层必须是磁盘纹理，且不能是渲染目标或嵌套数组");
                    return result;
                }

                layer.name=src->name.IsEmpty()?MakeLayerNameFromURI(layer.uri):src->name;
                if(layer.name.IsEmpty())
                {
                    Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                         MakeField("layers",i,"name"),"无法推导层名，请显式写 name");
                    return result;
                }

                layer.guid=src->guid;
                layer.content_hash=src->content_hash;

                if(!layer.guid.IsEmpty())
                {
                    hgl::asset::AssetID guid;
                    if(!hgl::asset::AssetID::Parse(layer.guid,guid))
                    {
                        Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                             MakeField("layers",i,"guid"),"不是合法的 AssetID");
                        return result;
                    }
                }

                for(int j=0;j<out.layers.GetCount();++j)
                {
                    if(out.layers[j]->name==layer.name)
                    {
                        Fail(out_error,result,TextureArraySpecParseResult::InvalidValue,
                             MakeField("layers",i,"name"),"层名重复："+layer.name);
                        return result;
                    }
                }

                out.layers.Add(new TextureArrayLayerSpec(layer));
            }

            return TextureArraySpecParseResult::OK;
        }

        return TextureArraySpecParseResult::InvalidValue;
    }

    TextureArraySpecParseResult ParseTextureArraySpecFile(const OSString &path,
                                                          TextureArraySpec &out,
                                                          TextureArraySpecParseError *out_error)
    {
        out=TextureArraySpec{};

        if(out_error)
            *out_error=TextureArraySpecParseError{};

        if(path.IsEmpty())
        {
            if(out_error)
                out_error->detail="路径为空";

            return TextureArraySpecParseResult::IoError;
        }

        AutoDeleteArray<uint8> buffer;
        int64 size=0;

        if(!ReadWholeFile(path,buffer,size))
        {
            if(out_error)
                out_error->detail=AnsiString("文件读不出来：")+ToAnsi(ToU8String(path));

            return TextureArraySpecParseResult::IoError;
        }

        return ParseTextureArraySpecText(reinterpret_cast<const char *>(buffer.data()),
                                         static_cast<int>(size),out,out_error);
    }
}//namespace hgl::scene
