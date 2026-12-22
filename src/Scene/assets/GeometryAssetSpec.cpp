#include <hgl/scene/assets/GeometryAssetFile.h>
#include <hgl/asset/generated/GeometrySerialize.gen.h>
#include <hgl/serialize/TomlCodec.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>

DEFINE_LOGGER_MODULE(GeometryAsset)
USE_MODULE_LOGGER(GeometryAsset)
#include <hgl/utf.h>



// 字段遍历代码全部在 `GeometrySerialize.gen.h` 里（`hgl::asset::generated`），
// 枚举拼写表在各枚举定义处的 `HGL_ENUM_BEGIN` 登记块里，本文件只保留文本入口与
// 跨字段策略。

namespace hgl::scene
{
    namespace
    {
        /**
         * 失败键的原始写法（如 `"hypercube"`）只对诊断有价值：值树丢掉了「作者
         * 写了什么」这一层，按失败路径回原节点把它取出来。
         */
        AnsiString OriginalText(const hgl::serialize::Value &root, const char *path)
        {
            const hgl::serialize::Value *node = root.FindByPath(path);

            if (!node || !node->IsString())
                return AnsiString();

            const U8String &text = node->GetString();
            return AnsiString(reinterpret_cast<const char *>(text.c_str()), text.Length());
        }
    }//namespace

    bool ParseGeometryAssetSpec(const char *content, size_t size, const os_char *debug_name, GeometryAssetSpec &out_spec)
    {
        // 先归零：解析器会被复用在同一个 `out_spec` 上，上一次的 `Presence` 记录
        // （哪几张 `[builtin.<shape>]` 表存在过）不能残留下来冒充本次输入。
        out_spec = GeometryAssetSpec{};

        if (!content || size == 0)
        {
            MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: empty content for ") + OSString(debug_name));
            return false;
        }

        hgl::serialize::Value          root;
        hgl::serialize::TomlParseError toml_error;

        if (!hgl::serialize::FromTomlText(content, size, root, &toml_error))
        {
            MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: TOML parse error in ")
                     + OSString(debug_name) + OS_TEXT(": ") + ToOSString(toml_error.Format().c_str()));
            return false;
        }

        if (!root.IsTable())
        {
            MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: root is not a table in ") + OSString(debug_name));
            return false;
        }

        // `schema` 单独先看：它决定这张字段表还能不能按当前契约解释，报错也要有
        // 独立措辞。缺键时 `schema_node` 为空，与「写了别的版本」同样被挡住。
        {
            const hgl::serialize::Value *schema_node  = root.FindFieldExact("schema");
            int64_t                      schema_value = 0;

            if (!schema_node || !schema_node->GetInt(schema_value) || schema_value != 1)
            {
                MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: unsupported schema in ") + OSString(debug_name));
                return false;
            }
        }

        // 逐字段解析（`type` / `builtin` / `file` 的键名覆盖、形状与顶点格式的拼写、
        // `[builtin.<shape>]` 各子表的展开）全部来自 `GeometrySerialize.gen.h` ——
        // 本文件不再认识任何键名。
        {
            hgl::serialize::Archive archive;

            if (!hgl::serialize::ReadFromValue(root, out_spec, &archive))
            {
                const AnsiString failed_path(archive.FailedPath());
                const AnsiString raw_text(OriginalText(root, failed_path.c_str()));

                if (failed_path == "type")
                {
                    MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: unknown type '")
                             + ToOSString(raw_text.c_str()) + OS_TEXT("' in ") + OSString(debug_name));
                }
                else if (failed_path == "shape")
                {
                    MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: unknown shape '")
                             + ToOSString(raw_text.c_str()) + OS_TEXT("' in ") + OSString(debug_name));
                }
                else if (failed_path.StartsWith("vertex_format"))
                {
                    MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: unknown normal vertex format '")
                             + ToOSString(raw_text.c_str()) + OS_TEXT("' in ") + OSString(debug_name));
                }
                else if (failed_path.StartsWith("builtin"))
                {
                    MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: invalid shape parameter value/type at '")
                             + ToOSString(failed_path.c_str()) + OS_TEXT("' in ") + OSString(debug_name));
                }
                else
                {
                    MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: field '")
                             + ToOSString(failed_path.c_str()) + OS_TEXT("' is invalid (")
                             + ToOSString(archive.ErrorMessage()) + OS_TEXT(") in ") + OSString(debug_name));
                }

                return false;
            }
        }

        // 以下全是**跨字段策略**（`type` 决定哪条分支必填哪些键），不属于字段规约。
        if (out_spec.kind == GeometryAssetKind::File)
        {
            if (out_spec.file_path.IsEmpty())
            {
                MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: missing 'file' attribute for file geometry in ") + OSString(debug_name));
                return false;
            }

            return true;
        }

        // builtin：`shape` 必填。类内缺省值（球体）不能顶替作者的声明 —— 静默变成
        // 球体比报错更难查。`[builtin.<shape>]` 的那张表读没读到不影响这条判断：
        // 表不存在时该形状的参数全是类内缺省值。
        if (!root.FindFieldExact("shape"))
        {
            MLogError(GeometryAsset,OS_TEXT("ParseGeometryAssetSpec: missing 'shape' for builtin geometry in ") + OSString(debug_name));
            return false;
        }

        return true;
    }

    bool LoadGeometryAssetSpecFromTOML(const OSString &filename, GeometryAssetSpec &out_spec)
    {
        hgl::io::OpenFileInputStream opener(filename);
        if (!opener)
        {
            MLogError(GeometryAsset,OS_TEXT("LoadGeometryAssetSpecFromTOML: cannot open file ") + filename);
            return false;
        }

        const int64 size = opener->GetSize();
        if (size <= 0 || size > 16 * 1024 * 1024)
        {
            MLogError(GeometryAsset,OS_TEXT("LoadGeometryAssetSpecFromTOML: invalid file size in ") + filename);
            return false;
        }

        hgl::AutoDeleteArray<char> buffer(static_cast<size_t>(size) + 1);
        if (!buffer || opener->Read(buffer.data(), size) != size)
        {
            MLogError(GeometryAsset,OS_TEXT("LoadGeometryAssetSpecFromTOML: read failed in ") + filename);
            return false;
        }
        buffer[static_cast<size_t>(size)] = '\0';

        if (!ParseGeometryAssetSpec(buffer.data(), static_cast<size_t>(size), filename.c_str(), out_spec))
            return false;

        if (out_spec.name.IsEmpty())
        {
            const OSString stem = hgl::filesystem::GetStem(filename);
            const U8String u8_stem = ToU8String(stem);
            out_spec.name = AnsiString(reinterpret_cast<const char *>(u8_stem.c_str()), u8_stem.Length());
        }

        return true;
    }

}//namespace hgl::scene
