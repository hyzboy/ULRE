#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/mtl/GlslModule.h>
#include <hgl/mtl/GlslModuleFile.h>
#include <hgl/shader/ShaderSemanticTypes.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ValueArray.h>

namespace hgl::mtl
{
    /// One source supplied by an asset store or directory scan. The registry owns
    /// no IO policy: readable=false records a read failure without parsing text.
    struct GlslModuleTextInput
    {
        shader::ShaderSource text;
        shader::ShaderIncludePath include_path;
        OSString source_root;
        OSString source_path;
        AnsiString read_error;
        bool readable = true;
    };

    class GlslModuleRegistry
    {
        // Registered modules in registration order. Identity is the module
        // name (unique per registry); lookups are linear over a small set
        // (~tens of modules), avoiding a second identity track.
        hgl::ValueArray<const GlslModuleDefinition *> modules;

        // File-backed module payloads. Entries are heap objects with stable
        // addresses; GlslModuleDefinition pointers inside each entry point
        // into the entry itself.
        ManagedArray<GlslModuleFileData> file_data;

    public:
        bool Register(const GlslModuleDefinition &definition);

        /**
         * Recursively scan a directory for `.glsl` files and register every
         * file that carries a `// @ulre` metadata block.
         *
         * @param directory    Root directory to scan recursively.
         * @param out_file_count  Receives the number of registered modules
         *                        (may be nullptr).
         * @param out_error_count Receives the number of files skipped due to
         *                        read/parse/duplicate errors (may be nullptr).
         * @return false when the directory could not be scanned.
         */
        bool LoadDirectory(const OSString &directory,
                           int *out_file_count = nullptr,
                           int *out_error_count = nullptr);

        /**
         * Register an ordered batch of already located module texts without IO.
         * Entries are processed in order with one shared dependency-finalization
         * pass. readable=false counts as an error and never reaches the parser.
         * parse failures, duplicate names and incomplete dependencies keep the
         * same counting and rejection rules as LoadDirectory.
         */
        void LoadModuleTexts(const ManagedArray<GlslModuleTextInput> &inputs,
                             const OSString &origin,
                             int *out_file_count = nullptr,
                             int *out_error_count = nullptr);

        const GlslModuleDefinition *FindByName(const char *name) const;
        /// Source of the active file-backed definition; null for metadata-only entries.
        const GlslModuleFileData *FindFileByName(const char *name) const;

        /// Remove the module registered under `name` (used when a module's
        /// dependency/conflict graph is incomplete). Returns false when absent.
        bool RemoveByName(const char *name);

        int GetCount() const { return modules.GetCount(); }

        /**
         * Access a module by iteration index. The order is not guaranteed to be
         * stable across calls; consumers that need determinism must sort.
         */
        const GlslModuleDefinition *GetModuleByIndex(const int index) const;
        void Clear() { modules.Clear(); file_data.Clear(); }

    private:
        /// 解析并注册单条模块文本。1=注册成功，0=无 @ulre 被跳过，-1=失败。
        /// source_root/source_path 仅用于溯源日志与字段填充（包内加载时
        /// source_root 可为空、source_path 为展示用来源）。
        int RegisterModuleText(const shader::ShaderSource &text,
                               const shader::ShaderIncludePath &include_path,
                               const OSString &source_root,
                               const OSString &source_path);

        /// 两种加载器共用的收尾：依赖/引用一致性校验、不完整模块剔除、
        /// 生产侧元数据校验与汇总日志（Pass 2 及之后）。
        void FinishRegistration(int first_new_file_index,
                                int &file_count,
                                int &error_count,
                                const OSString &origin);
    };

}
