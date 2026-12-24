#include <hgl/mtl/GlslModuleFile.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/render/contracts/ShaderStageDef.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    namespace
    {
        constexpr char ULRE_PREFIX[] = "// @ulre ";
        constexpr size_t ULRE_PREFIX_LENGTH = sizeof(ULRE_PREFIX) - 1;

        // 单个 @ulre 指令 token 的容量。requires_capability 等长名单
        // （全部能力名 + '|'）可达 ~160 字符，留出余量避免截断。
        constexpr int TOKEN_CAPACITY = 256;

        size_t TextLength(const char *text) noexcept
        {
            if (!text)
                return 0;
            size_t length = 0;
            while (text[length] != 0)
                ++length;
            return length;
        }

        bool EqualsText(const char *text, const char *literal) noexcept
        {
            if (!text || !literal)
                return false;
            const size_t literal_length = TextLength(literal);
            for (size_t i = 0; i < literal_length; ++i)
                if (text[i] != literal[i])
                    return false;
            return text[literal_length] == 0;
        }

        bool SegmentEquals(const char *data,
                           const size_t length,
                           const char *literal) noexcept
        {
            if (!data || !literal || length != TextLength(literal))
                return false;
            for (size_t i = 0; i < length; ++i)
                if (data[i] != literal[i])
                    return false;
            return true;
        }

        bool StartsWith(const char *data,
                        const size_t data_length,
                        const char *literal,
                        const size_t literal_length) noexcept
        {
            if (!data || !literal || data_length < literal_length)
                return false;
            for (size_t i = 0; i < literal_length; ++i)
                if (data[i] != literal[i])
                    return false;
            return true;
        }

        const char *FindLineBreak(const char *cursor, const char *end) noexcept
        {
            while (cursor < end && *cursor != '\n')
                ++cursor;
            return cursor < end ? cursor : nullptr;
        }

        bool ContainsNulByte(const char *data, const int length) noexcept
        {
            for (int i = 0; i < length; ++i)
                if (data[i] == 0)
                    return true;
            return false;
        }

        const char *SkipSpaces(const char *cursor, const char *line_end)
        {
            while (cursor < line_end && (*cursor == ' ' || *cursor == '\t'))
                ++cursor;
            return cursor;
        }

        // Reads one whitespace-delimited token. Returns the position after the
        // token, or nullptr when no token is present. The token is written into
        // out (NUL-terminated, bounded by out_capacity).
        const char *ReadToken(const char *cursor, const char *line_end,
                              char *out, const int out_capacity)
        {
            cursor = SkipSpaces(cursor, line_end);
            if (cursor >= line_end)
                return nullptr;

            int written = 0;
            while (cursor < line_end && *cursor != ' ' && *cursor != '\t')
            {
                if (written + 1 < out_capacity)
                    out[written++] = *cursor;
                ++cursor;
            }
            out[written] = 0;
            return cursor;
        }

        bool ParseSignedInt(const char *token, int &out_value) noexcept
        {
            if (!token || !*token)
                return false;

            const char *cursor = token;
            bool negative = false;
            if (*cursor == '-')
            {
                negative = true;
                ++cursor;
            }
            else if (*cursor == '+')
            {
                ++cursor;
            }

            if (!*cursor)
                return false;

            uint64 value = 0;
            for (; *cursor; ++cursor)
            {
                if (*cursor < '0' || *cursor > '9')
                    return false;
                value = value * 10 + uint64(*cursor - '0');
                if (value > 0x7fffffff)
                    return false;
            }

            out_value = negative
                ? -int32(value)
                : int32(value);
            return true;
        }

        bool ParseUnsignedInt(const char *token, uint32 &out_value) noexcept
        {
            if (!token || !*token)
                return false;

            const char *cursor = token;
            int base = 10;
            if (token[0] == '0' && (token[1] == 'x' || token[1] == 'X'))
            {
                base = 16;
                cursor += 2;
            }

            if (!*cursor)
                return false;

            uint64 value = 0;
            for (; *cursor; ++cursor)
            {
                const char c = *cursor;
                int digit;
                if (c >= '0' && c <= '9')
                    digit = c - '0';
                else if (c >= 'a' && c <= 'f')
                    digit = c - 'a' + 10;
                else if (c >= 'A' && c <= 'F')
                    digit = c - 'A' + 10;
                else
                    return false;

                const uint64 base_value = base == 16 ? 16ull : 10ull;
                if (value > (0xffffffffull - uint64(digit)) / base_value)
                    return false;
                value = value * base_value + uint64(digit);
            }

            out_value = uint32(value);
            return true;
        }

        bool ParseSlotRole(
            const char *token, ShaderModuleSlotRole &out_role) noexcept
        {
            // 上界用 SlotRoleCount 哨兵：新增 role 时无需改动此处。
            for (uint32 value = uint32(ShaderModuleSlotRole::Unknown) + 1;
                 value < uint32(ShaderModuleSlotRole::SlotRoleCount);
                 ++value)
            {
                const ShaderModuleSlotRole role = ShaderModuleSlotRole(value);
                if (EqualsText(token, GetShaderModuleSlotRoleName(role)))
                {
                    out_role = role;
                    return true;
                }
            }
            return false;
        }

        bool ParseCapabilityMask(
            const char *token, uint32 &out_mask) noexcept
        {
            static const struct
            {
                const char *name;
                ShaderModuleCapability capability;
            } capabilities[] =
            {
                { "surface_base_color", ShaderModuleCapability::SurfaceBaseColor },
                { "surface_normal", ShaderModuleCapability::SurfaceNormal },
                { "surface_metallic", ShaderModuleCapability::SurfaceMetallic },
                { "surface_roughness", ShaderModuleCapability::SurfaceRoughness },
                { "surface_opacity", ShaderModuleCapability::SurfaceOpacity },
                { "direct_light", ShaderModuleCapability::DirectLight },
                { "direct_diffuse", ShaderModuleCapability::DirectDiffuse },
                { "direct_specular", ShaderModuleCapability::DirectSpecular },
                { "direct_clearcoat", ShaderModuleCapability::DirectClearCoat },
                { "direct_sheen", ShaderModuleCapability::DirectSheen },
                { "direct_subsurface", ShaderModuleCapability::DirectSubsurface },
                { "shadow_factor", ShaderModuleCapability::ShadowFactor },
                { "ambient_diffuse", ShaderModuleCapability::AmbientDiffuse },
                { "ambient_specular", ShaderModuleCapability::AmbientSpecular },
                { "ambient_occlusion", ShaderModuleCapability::AmbientOcclusion },
                { "forward_output", ShaderModuleCapability::ForwardOutput }
            };

            out_mask = 0;
            const char *begin = token;
            while (begin && *begin)
            {
                const char *end = begin;
                while (*end && *end != '|')
                    ++end;
                const size_t length = size_t(end - begin);
                bool found = false;
                for (const auto &entry : capabilities)
                {
                    if (SegmentEquals(begin, length, entry.name))
                    {
                        out_mask |= uint32(entry.capability);
                        found = true;
                        break;
                    }
                }
                if (!found)
                    return false;
                begin = *end == '|' ? end + 1 : nullptr;
            }
            return out_mask != 0;
        }

        GlslModuleSemantic ParseSemantic(const char *token) noexcept
        {
            // T1：语义名字单一真源 GlslModule.h——此处不再维护平行 if-else 表。
            GlslModuleSemantic semantic = GlslModuleSemantic::Unknown;
            ParseGlslModuleSemantic(token, semantic);
            return semantic;    // 解析失败返回 Unknown（旧行为一致）
        }

        bool ParseSource(const char *token, GlslModuleCapabilitySource &out_source) noexcept
        {
            if (EqualsText(token, "GeometryAttribute")) out_source = GlslModuleCapabilitySource::GeometryAttribute;
            else if (EqualsText(token, "Resource")) out_source = GlslModuleCapabilitySource::Resource;
            else if (EqualsText(token, "ProducedSemantic")) out_source = GlslModuleCapabilitySource::ProducedSemantic;
            else return false;
            return true;
        }

        bool ParseNumericClassMask(const char *token, uint32 &out_mask) noexcept
        {
            uint32 mask = 0;
            const char *cursor = token;
            bool any_parsed = false;

            while (*cursor)
            {
                const char *segment_end = cursor;
                while (*segment_end && *segment_end != '|')
                    ++segment_end;
                const size_t length = size_t(segment_end - cursor);

                if (SegmentEquals(cursor, length, "Float"))
                    mask |= uint32(GlslModuleNumericClass::Float);
                else if (SegmentEquals(cursor, length, "SignedInteger"))
                    mask |= uint32(GlslModuleNumericClass::SignedInteger);
                else if (SegmentEquals(cursor, length, "UnsignedInteger"))
                    mask |= uint32(GlslModuleNumericClass::UnsignedInteger);
                else if (SegmentEquals(cursor, length, "Normalized"))
                    mask |= uint32(GlslModuleNumericClass::Normalized);
                else if (SegmentEquals(cursor, length, "Packed"))
                    mask |= uint32(GlslModuleNumericClass::Packed);
                else if (SegmentEquals(cursor, length, "Any"))
                    any_parsed = true;
                else
                    return false;

                if (*segment_end != '|')
                    break;
                cursor = segment_end + 1;
            }

            if (mask == 0 && !any_parsed)
                return false;

            out_mask = any_parsed
                ? uint32(GlslModuleNumericClass::Any)
                : mask;
            return true;
        }

        bool ParseStageFlags(const char *token, uint32 &out_flags) noexcept
        {
            if (!token || !*token)
                return false;

            if (ParseUnsignedInt(token, out_flags))
                return true;

            out_flags = 0;
            const char *cursor = token;
            while (*cursor)
            {
                const char *segment_end = cursor;
                while (*segment_end && *segment_end != '|')
                    ++segment_end;
                const size_t length = size_t(segment_end - cursor);
                if (length == 0)
                    return false;

                // 与历史 VkShaderStageFlagBits 数值逐位一致；数值奇偶由 Render.Vulkan 断言。
                constexpr uint32 kAllGraphicsStageBits = 0x0000001Fu;

                uint32 bit = 0;
                if (SegmentEquals(cursor, length, "Mesh"))
                    bit = static_cast<uint32>(::hgl::render::ShaderStage::Mesh);
                else if (SegmentEquals(cursor, length, "Fragment"))
                    bit = static_cast<uint32>(::hgl::render::ShaderStage::Fragment);
                else if (SegmentEquals(cursor, length, "Compute"))
                    bit = static_cast<uint32>(::hgl::render::ShaderStage::Compute);
                else if (SegmentEquals(cursor, length, "AllGraphics"))
                    bit = kAllGraphicsStageBits;
                else if (SegmentEquals(cursor, length, "MeshFragment"))
                    bit = ::hgl::render::kMeshFragment;
                else
                    return false;

                out_flags |= bit;
                if (*segment_end != '|')
                    break;
                cursor = segment_end + 1;
            }

            return out_flags != 0;
        }

        bool ParseResourcePolicy(const char *token, bool &required, bool &fallback) noexcept
        {
            if (EqualsText(token, "required"))
                required = true;
            else if (EqualsText(token, "optional"))
                required = false;
            else if (EqualsText(token, "fallback"))
                fallback = true;
            else if (EqualsText(token, "strict"))
                fallback = false;
            else
                return false;
            return true;
        }
    }

    const char *GetGlslModuleParseResultName(const GlslModuleParseResult result) noexcept
    {
        switch (result)
        {
            case GlslModuleParseResult::Skipped: return "Skipped";
            case GlslModuleParseResult::OK: return "OK";
            case GlslModuleParseResult::MissingBegin: return "MissingBegin";
            case GlslModuleParseResult::DuplicateBegin: return "DuplicateBegin";
            case GlslModuleParseResult::MissingEnd: return "MissingEnd";
            case GlslModuleParseResult::UnknownDirective: return "UnknownDirective";
            case GlslModuleParseResult::DuplicateDirective: return "DuplicateDirective";
            case GlslModuleParseResult::MissingDirectiveArgument: return "MissingDirectiveArgument";
            case GlslModuleParseResult::InvalidKind: return "InvalidKind";
            case GlslModuleParseResult::InvalidSemantic: return "InvalidSemantic";
            case GlslModuleParseResult::InvalidSource: return "InvalidSource";
            case GlslModuleParseResult::InvalidNumericClass: return "InvalidNumericClass";
            case GlslModuleParseResult::InvalidNumber: return "InvalidNumber";
            case GlslModuleParseResult::InvalidResource: return "InvalidResource";
            case GlslModuleParseResult::InvalidStage: return "InvalidStage";
            case GlslModuleParseResult::InvalidSlotRole: return "InvalidSlotRole";
            case GlslModuleParseResult::InvalidCapability: return "InvalidCapability";
            case GlslModuleParseResult::InvalidDependency: return "InvalidDependency";
            case GlslModuleParseResult::EmbeddedNul: return "EmbeddedNul";
            default: return "Unknown";
        }
    }

    GlslModuleParseResult ParseGlslModuleFile(const char *content,
                                                      const int content_size,
                                                      GlslModuleFileData &out_data) noexcept
    {
        if (!content || content_size <= 0)
            return GlslModuleParseResult::Skipped;
        if (ContainsNulByte(content, content_size))
            return GlslModuleParseResult::EmbeddedNul;

        const char *end = content + content_size;
        const char *cursor = content;

        bool in_block = false;
        bool saw_any_ulre = false;
        bool saw_end = false;
        bool saw_kind = false;
        bool saw_priority = false;
        char token[TOKEN_CAPACITY];

        while (cursor < end && !saw_end)
        {
            const char *line_break = FindLineBreak(cursor, end);
            const char *line_end = line_break ? line_break : end;

            if (line_end > cursor && line_end[-1] == '\r')
                --line_end;

            const ptrdiff_t line_length = line_end - cursor;
            if (StartsWith(cursor, size_t(line_length), ULRE_PREFIX, ULRE_PREFIX_LENGTH))
            {
                saw_any_ulre = true;

                const char *directive_cursor = cursor + ULRE_PREFIX_LENGTH;
                const char *after_keyword = ReadToken(directive_cursor, line_end, token, sizeof(token));

                if (!after_keyword || !token[0])
                {
                    if (!in_block)
                        return GlslModuleParseResult::MissingBegin;
                    return GlslModuleParseResult::UnknownDirective;
                }

                if (EqualsText(token, "begin"))
                {
                    if (in_block)
                        return GlslModuleParseResult::DuplicateBegin;
                    in_block = true;
                }
                else if (EqualsText(token, "end"))
                {
                    if (!in_block)
                        return GlslModuleParseResult::MissingBegin;
                    in_block = false;
                    saw_end = true;
                }
                else if (!in_block)
                {
                    return GlslModuleParseResult::MissingBegin;
                }
                else if (EqualsText(token, "name"))
                {
                    if (out_data.name.Length() != 0)
                        return GlslModuleParseResult::DuplicateDirective;

                    const char *next = ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !token[0])
                        return GlslModuleParseResult::MissingDirectiveArgument;
                    if (!out_data.name.Assign(token))
                        return GlslModuleParseResult::InvalidDependency;
                }
                else if (EqualsText(token, "kind"))
                {
                    if (saw_kind)
                        return GlslModuleParseResult::DuplicateDirective;

                    const char *next = ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !token[0])
                        return GlslModuleParseResult::MissingDirectiveArgument;

                    GlslModuleKind kind;
                    if (!ParseGlslModuleKind(token, kind))
                        return GlslModuleParseResult::InvalidKind;
                    out_data.kind = kind;
                    saw_kind = true;
                }
                else if (EqualsText(token, "priority"))
                {
                    if (saw_priority)
                        return GlslModuleParseResult::DuplicateDirective;

                    const char *next = ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !token[0])
                        return GlslModuleParseResult::MissingDirectiveArgument;

                    int value = 0;
                    if (!ParseSignedInt(token, value))
                        return GlslModuleParseResult::InvalidNumber;
                    out_data.priority = value;
                    saw_priority = true;
                }
                else if (EqualsText(token, "slot"))
                {
                    if (out_data.slot_role != ShaderModuleSlotRole::Unknown)
                        return GlslModuleParseResult::DuplicateDirective;
                    const char *next =
                        ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !ParseSlotRole(token, out_data.slot_role))
                        return GlslModuleParseResult::InvalidSlotRole;
                }
                else if (EqualsText(token, "provides_capability")
                      || EqualsText(token, "requires_capability"))
                {
                    const bool provides =
                        EqualsText(token, "provides_capability");
                    uint32 capabilities = 0;
                    const char *next =
                        ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !ParseCapabilityMask(token, capabilities))
                        return GlslModuleParseResult::InvalidCapability;
                    uint32 &target =
                        provides
                            ? out_data.provided_capabilities
                            : out_data.required_capabilities;
                    if (target != 0)
                        return GlslModuleParseResult::DuplicateDirective;
                    target = capabilities;
                }
                else if (EqualsText(token, "texture_reference"))
                {
                    GlslModuleTextureReferenceRequirement
                        requirement;
                    const char *next =
                        ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !IsValidMaterialTextureName(token))
                        return GlslModuleParseResult::InvalidResource;

                    AnsiString *texture_name =
                        out_data.texture_reference_name_storage.Create();
                    if (!texture_name)
                        return GlslModuleParseResult::InvalidResource;
                    *texture_name = token;
                    requirement.texture_name = texture_name->c_str();

                    next = ReadToken(next, line_end, token, sizeof(token));
                    if (!next || !ParseStageFlags(token, requirement.stage_flags))
                        return GlslModuleParseResult::InvalidStage;

                    while ((next =
                                ReadToken(next, line_end, token, sizeof(token)))
                           != nullptr)
                    {
                        if (!ParseResourcePolicy(
                                token,
                                requirement.required,
                                requirement.allow_fallback))
                            return GlslModuleParseResult::InvalidResource;
                    }
                    out_data.texture_reference_requirements.Add(requirement);
                }
                else if (EqualsText(token, "sampler_reference"))
                {
                    // <sampler-preset-name> [required|optional]
                    GlslModuleSamplerReferenceRequirement requirement;
                    const char *next =
                        ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !IsValidMaterialTextureName(token))
                        return GlslModuleParseResult::InvalidResource;

                    AnsiString *sampler_name =
                        out_data.sampler_reference_name_storage.Create();
                    if (!sampler_name)
                        return GlslModuleParseResult::InvalidResource;
                    *sampler_name = token;
                    requirement.sampler_name = sampler_name->c_str();

                    next = ReadToken(next, line_end, token, sizeof(token));
                    if (next && token[0])
                    {
                        if (EqualsText(token, "optional"))
                            requirement.required = false;
                        else if (!EqualsText(token, "required"))
                            return GlslModuleParseResult::InvalidResource;
                    }
                    out_data.sampler_reference_requirements.Add(requirement);
                }
                else if (EqualsText(token, "require"))
                {
                    GlslModuleSemanticRequirement requirement;

                    // <source> <semantic> [<numclass> [<min> [<max>]]]
                    const char *next = ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !token[0])
                        return GlslModuleParseResult::MissingDirectiveArgument;
                    if (!ParseSource(token, requirement.source))
                        return GlslModuleParseResult::InvalidSource;

                    next = ReadToken(next, line_end, token, sizeof(token));
                    if (!next || !token[0])
                        return GlslModuleParseResult::MissingDirectiveArgument;
                    requirement.semantic = ParseSemantic(token);
                    if (requirement.semantic == GlslModuleSemantic::Unknown)
                        return GlslModuleParseResult::InvalidSemantic;

                    next = ReadToken(next, line_end, token, sizeof(token));
                    if (next && token[0])
                    {
                        uint32 mask = 0;
                        if (!ParseNumericClassMask(token, mask))
                            return GlslModuleParseResult::InvalidNumericClass;
                        requirement.numeric_class_mask = mask;

                        next = ReadToken(next, line_end, token, sizeof(token));
                        if (next && token[0])
                        {
                            uint32 min_components = 0;
                            if (!ParseUnsignedInt(token, min_components))
                                return GlslModuleParseResult::InvalidNumber;
                            requirement.min_component_count = uint8(min_components);

                            next = ReadToken(next, line_end, token, sizeof(token));
                            if (next && token[0])
                            {
                                uint32 max_components = 0;
                                if (!ParseUnsignedInt(token, max_components))
                                    return GlslModuleParseResult::InvalidNumber;
                                requirement.max_component_count = uint8(max_components);
                            }
                        }
                    }

                    out_data.semantic_requirements.Add(requirement);
                }
                else if (EqualsText(token, "provide"))
                {
                    const char *next = ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !token[0])
                        return GlslModuleParseResult::MissingDirectiveArgument;

                    const GlslModuleSemantic semantic = ParseSemantic(token);
                    if (semantic == GlslModuleSemantic::Unknown)
                        return GlslModuleParseResult::InvalidSemantic;
                    out_data.semantic_provides.Add(semantic);
                }
                else if (EqualsText(token, "uses"))
                {
                    const char *next = ReadToken(after_keyword, line_end, token, sizeof(token));
                    if (!next || !token[0])
                        return GlslModuleParseResult::MissingDirectiveArgument;

                    shader::ShaderIdentifier *dependency =
                        out_data.pending_module_requirements.Create();
                    if (!dependency || !dependency->Assign(token))
                        return GlslModuleParseResult::InvalidDependency;
                }
                else
                {
                    return GlslModuleParseResult::UnknownDirective;
                }
            }

            cursor = line_break ? line_break + 1 : end;
        }

        if (!saw_any_ulre)
            return GlslModuleParseResult::Skipped;

        if (in_block)
            return GlslModuleParseResult::MissingEnd;

        return GlslModuleParseResult::OK;
    }

    int CollectGlslModuleIncludePaths(const char *content,
                                           const int content_size,
                                           AnsiStringList &out_paths) noexcept
    {
        if (!content || content_size <= 0)
            return 0;

        const int begin_count = out_paths.GetCount();
        const char *end = content + content_size;
        const char *cursor = content;

        while (cursor < end)
        {
            const char *line_break = FindLineBreak(cursor, end);
            const char *line_end = line_break ? line_break : end;

            const char *scan = SkipSpaces(cursor, line_end);

            // `#include` 必须位于行首（前导空白除外）：以 `//` 或 `/*` 开头的
            // 注释行因此天然被排除，不会把被注释掉的 include 当成依赖。
            if (StartsWith(scan, size_t(line_end - scan), "#include", 8))
            {
                scan = SkipSpaces(scan + 8, line_end);

                if (scan < line_end && (*scan == '"' || *scan == '<'))
                {
                    const char closing = *scan == '"' ? '"' : '>';
                    const char *name_begin = scan + 1;
                    const char *name_end = name_begin;
                    while (name_end < line_end && *name_end != closing)
                        ++name_end;

                    if (name_end > name_begin)
                        out_paths.Add(
                            AnsiString(name_begin, int(name_end - name_begin)));
                }
            }

            cursor = line_break ? line_break + 1 : end;
        }

        return out_paths.GetCount() - begin_count;
    }
}
