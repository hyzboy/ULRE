#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/scene/assets/TextureURI.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/String.h>

/**
 * 纹理数组（`Texture2DArray`）的**层装配规约**。
 *
 * ── 要解决的问题 ───────────────────────────────────────────────────────────
 * 示例里建一张 2D 数组一直是三段硬编码：
 * 1. 先加载第 0 层当「探针」，只为拿 `width/height/format/mip`；
 * 2. `CreateTexture2DArray` 用探针的尺寸建空数组；
 * 3. `for(layer...) LoadTexture2DArray(array, layer, 文件)` 逐层填。
 *
 * 这套流程本身没错，问题是**层清单写在代码里**：文件夹名字表（`PBR_FOLDER_NAME[]`）、
 * 层数（`GRID_SIZE`）、每层的 `baseColor.Tex2D` / `normal.Tex2D` 约定全是 C++ 常量。
 * 换个贴图集就要改代码、重编译；同一份清单在 `CascadeShadowMap` / `PBRSpheres` /
 * `SingleSphereMaterialSwitch` / `AlphaTestShadow` 里各抄一遍。
 *
 * 现在层清单搬进 `*.texarray.toml`，代码只留一个 URI：
 *
 * ```toml
 * schema = 1
 * name   = "csm_pbr_baseColor_array"
 *
 * [[layers]]
 * name = "concrete_plain"
 * uri  = "file:res/image/pbr/Concrete_Plain/baseColor.Tex2D"
 * ```
 *
 * ── 模式 2 的显式契约 ────────────────────────────────────────────────────────
 * `width` / `height` / `format` / `mipmaps` / `mip_policy` 是数组级必填声明。数组在
 * 读取任何层之前就能准备缓冲和预算，不再为了取得元数据创建第 0 层 GPU 探针。
 * 每层实际头信息必须满足该契约，不一致即整组失败。详见
 * `doc/texture-array-asset-contract.md`。
 *
 * 作者态可选保存工具维护的 `id`、层 `guid` 与 `content_hash`；发布态只保留数组
 * 契约、身份和有序层 GUID。
 */

namespace hgl::scene
{
    /// 规约版本；模式 2 要求显式数组契约。模式 1 在迁移完成前仅允许作者态兼容解析。
    inline constexpr int kTextureArraySpecSchema = 2;

    /// 单个数组的层数上限（防御性；真实用途在 1..16）
    inline constexpr int kTextureArrayMaxLayers = 64;

    /// 数组规约文件扩展名
    inline constexpr os_char kTextureArraySpecExtension[] = OS_TEXT(".texarray.toml");

    /// `texarray:@<name>` 在 res 包内的默认逻辑目录（开发态落 TOML，发布态由索引选 .fb）
    inline constexpr os_char kTextureArrayDefaultDirectory[] = OS_TEXT("res/image/texarray/");
    inline constexpr os_char kTextureArrayDefaultPack[] = OS_TEXT("pack(res):image/texarray/");

    /// 一层：名字（可选，用于日志）+ 来源纹理 URI
    struct TextureArrayLayerSpec
    {
        AnsiString  name;         ///<层名；文件里没写时由 URI 主干补齐
        OSString    uri;          ///<层来源（`file:<path>` 或裸路径；`rt:` 不支持）
        AnsiString  guid;         ///<模式 2：工具维护的层身份
        AnsiString  content_hash; ///<模式 2：工具维护的源内容哈希（不进入发布态）
    };

    /// 一个 2D 数组的完整装配规约
    struct TextureArraySpec
    {
        int         schema  = kTextureArraySpecSchema;
        AnsiString  id;                         ///<模式 2：工具维护的数组身份
        AnsiString  name;                       ///<数组名（决定纹理对象名与日志）
        uint32_t    width   = 0;                ///<模式 2：显式宽度
        uint32_t    height  = 0;                ///<模式 2：显式高度
        AnsiString  format;                     ///<模式 2：规范像素格式名
        uint32_t    mipmaps = 0;                ///<模式 2 必填；模式 1 的 0 仅表示待迁移
        AnsiString  mip_policy;                 ///<模式 2："source" 或 "generate"
        ManagedArray<TextureArrayLayerSpec> layers;
    };

    /// 解析结果码。`Skipped` 只用于空输入（与数据块层保持同一套语义）
    enum class TextureArraySpecParseResult : uint8
    {
        OK = 0,
        Skipped,        ///<空输入，什么都没做
        IoError,        ///<文件读不出来
        InvalidValue,   ///<语法/取值/结构错误
        UnknownKey,     ///<出现了规约里没有的键

        ENUM_CLASS_RANGE(OK, UnknownKey)
    };

    /// 解析失败时的定位信息（写日志与句柄失败原因都用它）
    struct TextureArraySpecParseError
    {
        int         line = 0;       ///<TOML 语法错误的行号（结构错误为 0）
        AnsiString  field;          ///<出错字段路径，如 `layers[2].uri`
        AnsiString  detail;         ///<人类可读原因

        /// 拼成一句可直接展示的文本
        AnsiString Format() const;
    };

    const char *GetTextureArraySpecParseResultName(TextureArraySpecParseResult result);

    /**
     * @brief TOML 文本 → `TextureArraySpec`。
     *
     * 校验项（任一不满足即 `InvalidValue`，不返回半成品）：
     * - `schema` 必须存在且等于 `kTextureArraySpecSchema`；
     * - `name` 非空；
     * - `layers` 至少一层、至多 `kTextureArrayMaxLayers` 层；
     * - 每层 `uri` 非空且是文件来源（`rt:` 不是磁盘纹理，不能当数组层）；
     * - 层名（显式写的，或由 URI 主干补的）互不相同 —— 同名的两层无法在诊断里区分。
     */
    TextureArraySpecParseResult ParseTextureArraySpecText(const char *content,
                                                          int content_size,
                                                          TextureArraySpec &out,
                                                          TextureArraySpecParseError *out_error = nullptr);

    /// 读文件并解析（唯一涉及 IO 的入口）
    TextureArraySpecParseResult ParseTextureArraySpecFile(const OSString &path,
                                                          TextureArraySpec &out,
                                                          TextureArraySpecParseError *out_error = nullptr);

    /**
     * 按 URI 加载数组契约：支持开发态 TOML 和经索引解析的发布态 FlatBuffers。
     * 发布态解码后核对数组 ID 与层 GUID，并把层转换为同包的 ID 引用，不含路径。
     */
    bool LoadTextureArraySpec(const TextureURI &uri,
                              TextureArraySpec &out,
                              TextureArraySpecParseError *out_error = nullptr);

    /// 已异步读回的规约字节解析（开发态 TOML / 发布态 FlatBuffers）。
    bool ParseTextureArraySpecBytes(const TextureURI &uri,
                                    const void *data,
                                    int64 size,
                                    bool is_flatbuffer,
                                    TextureArraySpec &out,
                                    TextureArraySpecParseError *out_error = nullptr);

    /// 由路径推出数组名：`.../csm_pbr_baseColor_array.texarray.toml` → `csm_pbr_baseColor_array`
    AnsiString MakeTextureArrayNameFromPath(const OSString &path);

    /**
     * @brief `texarray:` URI → 实际的规约文件路径。
     *
     * - `texarray:file:<path>` → `<path>` 原样返回；
     * - `texarray:@<name>`     → 先经 res 索引解析 `image/texarray/<name>`（优先 .fb），
     *   未挂载索引时退回 `<kTextureArrayDefaultDirectory><name>.texarray.toml`；
     * - `texarray:pack(...):...` → 经挂载索引/包路径解析；
     * - 其它（含非 `texarray:` 的 URI）→ 空。
     */
    OSString ResolveTextureArraySpecPath(const TextureURI &uri);
}//namespace hgl::scene
