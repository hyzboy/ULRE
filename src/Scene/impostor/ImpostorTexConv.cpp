#include<hgl/scene/impostor/ImpostorTexConv.h>

#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/vk/Format.h>
#include<hgl/2d/TGA.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Filename.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/io/FileOutputStream.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/MemoryUtil.h>
#include<hgl/sync/Atomic.h>
#include<hgl/utf.h>
#include<hgl/log/Log.h>
#include<glm/glm.hpp>
#include<cstdio>
#include<cstring>
#include<cmath>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include<windows.h>
#endif

DEFINE_LOGGER_MODULE(ImpostorTexConv)
USE_MODULE_LOGGER(ImpostorTexConv)

namespace hgl::scene::impostor
{
    const char *GetImpostorTexConvStatusName(const ImpostorTexConvStatus status) noexcept
    {
        switch (status)
        {
        case ImpostorTexConvStatus::Ok: return "ok";
        case ImpostorTexConvStatus::InvalidInput: return "invalid_input";
        case ImpostorTexConvStatus::TexConvNotFound: return "texconv_not_found";
        case ImpostorTexConvStatus::RuntimeMissing: return "runtime_missing";
        case ImpostorTexConvStatus::ProcessFailed: return "process_failed";
        case ImpostorTexConvStatus::Timeout: return "timeout";
        case ImpostorTexConvStatus::OutputMissing: return "output_missing";
        case ImpostorTexConvStatus::DecodeFailed: return "decode_failed";
        case ImpostorTexConvStatus::FormatMismatch: return "format_mismatch";
        case ImpostorTexConvStatus::IoFailed: return "io_failed";
        default: return "unknown";
        }
    }

    const char *GetImpostorTexConvFormatName(const ImpostorTexConvFormat format) noexcept
    {
        return format == ImpostorTexConvFormat::R8 ? "R8" : "RGBA8";
    }

    namespace
    {
        AnsiString ToAnsiUtf8(const OSString &str)
        {
            const U8String u = ToU8String(str);
            return AnsiString(reinterpret_cast<const char *>(u.c_str()), static_cast<int>(u.Length()));
        }

        bool ReadFileBytes(const OSString &path, ValueArray<uint8_t> &out)
        {
            out.Clear();
            io::OpenFileInputStream fis(path);
            if (!fis)
                return false;
            const int64 size = fis->GetSize();
            if (size < 0 || size > 256ll * 1024ll * 1024ll)
                return false;
            out.Resize(static_cast<int>(size));
            if (size == 0)
                return true;
            return fis->Read(out.GetData(), size) == size;
        }

        AnsiString ReadFileText(const OSString &path)
        {
            ValueArray<uint8_t> bytes;
            if (!ReadFileBytes(path, bytes) || bytes.GetCount() == 0)
                return AnsiString();
            return AnsiString(reinterpret_cast<const char *>(bytes.GetData()), bytes.GetCount());
        }

        bool WriteAll(io::FileOutputStream *os, const void *data, const size_t size)
        {
            if (!os)
                return false;
            if (size == 0u)
                return true;
            return os->Write(data, static_cast<int64>(size)) == static_cast<int64>(size);
        }

        uint8_t ClampByte(const int value)
        {
            return static_cast<uint8_t>(value < 0 ? 0 : (value > 255 ? 255 : value));
        }

        uint8_t RoundByte(const float value)
        {
            return ClampByte(static_cast<int>(value + 0.5f));
        }

        void FailTexConv(ImpostorTexConvResult &out, const ImpostorTexConvStatus status,
                         const AnsiString &message)
        {
            out.status = status;
            out.message = message;
            out.output_path.Clear();
            out.format_name.Clear();
            out.width = 0u;
            out.height = 0u;
            out.mipmaps = 0u;
            out.level0_bytes.Clear();
        }

        OSString ParentDirectory(const OSString &path)
        {
            return filesystem::GetParentPath(path, false);
        }

        OSString JoinFile(const OSString &dir, const OSString &name)
        {
            return filesystem::JoinPathWithFilename(dir, name);
        }

        OSString FindTexConvExecutable(const OSString &requested, AnsiString &message)
        {
            if (!requested.IsEmpty())
            {
                if (filesystem::FileExist(requested) && !filesystem::IsDirectory(requested))
                    return requested;
                message = "configured TexConv executable not found: ";
                message += ToAnsiUtf8(requested);
                return OSString();
            }
            OSString candidates[6];
            int candidate_count = 0;
#if defined(_WIN32)
            const DWORD env_len = GetEnvironmentVariableW(L"ULRE_TEXCONV_EXE", nullptr, 0u);
            if (env_len > 1u)
            {
                ValueArray<wchar_t> env;
                env.Resize(static_cast<int>(env_len));
                if (GetEnvironmentVariableW(L"ULRE_TEXCONV_EXE", env.GetData(), env_len) > 0u)
                    candidates[candidate_count++] = OSString(env.GetData());
            }
#endif
            OSString program_path;
            if (filesystem::GetCurrentProgramPath(program_path) && !program_path.IsEmpty())
                candidates[candidate_count++] = JoinFile(program_path, OS_TEXT("TexConv.exe"));
            candidates[candidate_count++] = OSString(OS_TEXT("build/out/Windows_64_Release/TexConv.exe"));
            candidates[candidate_count++] = OSString(OS_TEXT("Tools/TexConv/TexConv.exe"));
            candidates[candidate_count++] = OSString(OS_TEXT("src/Tools/TexConv/build/out/Windows_64_Release/TexConv.exe"));
            for (int i = 0; i < candidate_count; ++i)
            {
                const OSString &candidate = candidates[i];
                if (!candidate.IsEmpty() && filesystem::FileExist(candidate)
                 && !filesystem::IsDirectory(candidate))
                    return candidate;
            }
            message = "TexConv executable not found; set ImpostorTexConvOptions::texconv_executable or ULRE_TEXCONV_EXE";
            return OSString();
        }

        bool CheckTexConvRuntime(const OSString &exe_path, AnsiString &message)
        {
            const OSString dir = ParentDirectory(exe_path);
            const OSString required[] = {
                OS_TEXT("TexConvCore.dll"),
                OS_TEXT("TexImage.dll"),
                OS_TEXT("CORE_RL_MagickCore_.dll"),
                OS_TEXT("CORE_RL_MagickWand_.dll"),
                OS_TEXT("CORE_RL_Magick++_.dll"),
            };
            for (const OSString &name : required)
            {
                const OSString dep = JoinFile(dir, name);
                if (!filesystem::FileExist(dep))
                {
                    message = "missing TexConv runtime dependency: ";
                    message += ToAnsiUtf8(name);
                    message += " next to ";
                    message += ToAnsiUtf8(dir);
                    return false;
                }
            }
            return true;
        }

        enum class TexConvRunStatus
        {
            Ok = 0,
            LaunchFailed,
            ProcessFailed,
            Timeout,
            IoFailed,
        };

        struct TexConvRunResult
        {
            TexConvRunStatus status = TexConvRunStatus::Ok;
            uint32_t exit_code = 0u;
            AnsiString message;
            AnsiString log;
        };

#if defined(_WIN32)
        OSString QuoteWindowsArgument(const OSString &arg)
        {
            OSString out;
            out += OSString(OS_TEXT("\""));
            int backslashes = 0;
            const os_char *p = arg.c_str();
            for (int i = 0; i < arg.Length(); ++i)
            {
                const os_char ch = p[i];
                if (ch == OS_TEXT('\\'))
                {
                    ++backslashes;
                    continue;
                }
                if (ch == OS_TEXT('"'))
                {
                    for (int k = 0; k < backslashes * 2 + 1; ++k)
                        out += OSString(OS_TEXT("\\"));
                    out += OSString(OS_TEXT("\""));
                    backslashes = 0;
                    continue;
                }
                for (int k = 0; k < backslashes; ++k)
                    out += OSString(OS_TEXT("\\"));
                backslashes = 0;
                const os_char piece[2] = { ch, 0 };
                out += OSString(piece);
            }
            for (int k = 0; k < backslashes * 2; ++k)
                out += OSString(OS_TEXT("\\"));
            out += OSString(OS_TEXT("\""));
            return out;
        }

        TexConvRunResult RunTexConvProcess(const OSString &exe_path,
                                           const OSString *args,
                                           const int arg_count,
                                           const uint32_t timeout_ms,
                                           const OSString &log_path)
        {
            TexConvRunResult result;
            OSString command = QuoteWindowsArgument(exe_path);
            for (int i = 0; i < arg_count; ++i)
            {
                command += OSString(OS_TEXT(" "));
                command += QuoteWindowsArgument(args[i]);
            }
            ValueArray<os_char> command_line;
            command_line.Resize(command.Length() + 1);
            if (command.Length() > 0)
                mem_copy(command_line.GetData(), command.c_str(),
                         static_cast<size_t>(command.Length()));
            command_line[command.Length()] = 0;

            SECURITY_ATTRIBUTES sa{};
            sa.nLength = sizeof(sa);
            sa.bInheritHandle = TRUE;
            HANDLE log_handle = CreateFileW(log_path.c_str(), GENERIC_WRITE,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                            CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
            if (log_handle == INVALID_HANDLE_VALUE)
            {
                result.status = TexConvRunStatus::IoFailed;
                result.message = "cannot create TexConv log file";
                return result;
            }

            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESTDHANDLES;
            si.hStdOutput = log_handle;
            si.hStdError = log_handle;
            si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);

            PROCESS_INFORMATION pi{};
            const BOOL created = CreateProcessW(
                exe_path.c_str(),
                command_line.GetData(),
                nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                nullptr, &si, &pi);
            CloseHandle(log_handle);
            if (!created)
            {
                result.status = TexConvRunStatus::LaunchFailed;
                char err[128];
                snprintf(err, sizeof(err), "CreateProcessW failed (GetLastError=%lu)",
                         static_cast<unsigned long>(GetLastError()));
                result.message = err;
                result.log = ReadFileText(log_path);
                filesystem::FileDelete(log_path);
                return result;
            }
            CloseHandle(pi.hThread);

            const DWORD wait = WaitForSingleObject(pi.hProcess, timeout_ms);
            if (wait == WAIT_TIMEOUT)
            {
                TerminateProcess(pi.hProcess, 124u);
                WaitForSingleObject(pi.hProcess, 2000u);
                result.status = TexConvRunStatus::Timeout;
                result.message = "TexConv process timed out";
            }
            else if (wait != WAIT_OBJECT_0)
            {
                result.status = TexConvRunStatus::ProcessFailed;
                result.message = "TexConv process wait failed";
            }
            else
            {
                DWORD code = 0u;
                if (!GetExitCodeProcess(pi.hProcess, &code))
                {
                    result.status = TexConvRunStatus::ProcessFailed;
                    result.message = "GetExitCodeProcess failed";
                }
                else
                {
                    result.exit_code = static_cast<uint32_t>(code);
                    if (code != 0u)
                    {
                        result.status = TexConvRunStatus::ProcessFailed;
                        char err[128];
                        snprintf(err, sizeof(err), "TexConv exited with code %u",
                                 static_cast<unsigned int>(code));
                        result.message = err;
                    }
                }
            }
            CloseHandle(pi.hProcess);
            result.log = ReadFileText(log_path);
            filesystem::FileDelete(log_path);
            return result;
        }
#else
        TexConvRunResult RunTexConvProcess(const OSString &, const OSString *, const int,
                                           const uint32_t, const OSString &)
        {
            TexConvRunResult result;
            result.status = TexConvRunStatus::LaunchFailed;
            result.message = "TexConv CLI is only supported on Windows";
            return result;
        }
#endif

        void InitTex2DHeader(TextureFileHeader &header, const uint32_t width, const uint32_t height,
                             const uint32_t mipmaps, const ImpostorTexConvFormat format)
        {
            mem_zero(header);
            static const char sig[7] = { 'T', 'e', 'x', 't', 'u', 'r', 'e' };
            mem_copy(header.id_str, reinterpret_cast<const uint8_t *>(sig), 7u);
            header.version = 0u;
            header.type = static_cast<uint8_t>(VK_IMAGE_VIEW_TYPE_2D);
            header.width = width;
            header.height = height;
            header.layers = 1u;
            header.mipmaps = static_cast<uint8_t>(mipmaps);
            if (format == ImpostorTexConvFormat::R8)
            {
                header.pixel_format.channels = 1u;
                header.pixel_format.colors[0] = 'R';
                header.pixel_format.bits[0] = 8u;
            }
            else
            {
                header.pixel_format.channels = 4u;
                header.pixel_format.colors[0] = 'R';
                header.pixel_format.colors[1] = 'G';
                header.pixel_format.colors[2] = 'B';
                header.pixel_format.colors[3] = 'A';
                header.pixel_format.bits[0] = 8u;
                header.pixel_format.bits[1] = 8u;
                header.pixel_format.bits[2] = 8u;
                header.pixel_format.bits[3] = 8u;
            }
            header.pixel_format.datatype = static_cast<uint8_t>(hgl::vk::VulkanBaseType::UNORM);
        }

        bool ValidateTex2DFile(const OSString &path,
                               const ImpostorTexConvFormat expected_format,
                               const uint32_t expected_width,
                               const uint32_t expected_height,
                               const uint32_t expected_mipmaps,
                               ImpostorTexConvResult &out,
                               AnsiString &message)
        {
            ValueArray<uint8_t> bytes;
            if (!ReadFileBytes(path, bytes) || bytes.GetCount() <= static_cast<int>(TextureFileHeaderLength))
            {
                message = "converted Tex2D file missing/truncated";
                return false;
            }
            TextureFileHeader header{};
            VkFormat format = VK_FORMAT_UNDEFINED;
            uint32_t zero_bytes = 0u;
            uint32_t total_bytes = 0u;
            if (!DecodeTexture2DFromFileBytes(bytes.GetData(), bytes.GetCount(), header, format,
                                              zero_bytes, total_bytes))
            {
                message = "engine DecodeTexture2DFromFileBytes rejected converted Tex2D";
                return false;
            }
            const VkFormat want_format = expected_format == ImpostorTexConvFormat::R8
                ? PF_R8UN : PF_RGBA8UN;
            if (format != want_format)
            {
                message = "converted Tex2D format mismatch: expected ";
                message += expected_format == ImpostorTexConvFormat::R8 ? "R8" : "RGBA8";
                message += ", got format=";
                message += AnsiString::numberOf(static_cast<int>(format));
                return false;
            }
            if (expected_width > 0u && header.width != expected_width)
            {
                message = "converted Tex2D width mismatch";
                return false;
            }
            if (expected_height > 0u && header.height != expected_height)
            {
                message = "converted Tex2D height mismatch";
                return false;
            }
            if (header.mipmaps != expected_mipmaps)
            {
                message = expected_mipmaps == 1u
                    ? "converted Tex2D unexpectedly contains mipmaps (no-mip baseline requires 1)"
                    : "converted Tex2D mip count mismatch";
                return false;
            }
            if (zero_bytes == 0u || static_cast<uint64_t>(TextureFileHeaderLength) + total_bytes
                                    > static_cast<uint64_t>(bytes.GetCount()))
            {
                message = "converted Tex2D payload size invalid";
                return false;
            }
            const int payload_len = static_cast<int>(zero_bytes);
            out.level0_bytes.Resize(payload_len);
            mem_copy(out.level0_bytes.GetData(),
                     bytes.GetData() + TextureFileHeaderLength,
                     static_cast<size_t>(payload_len));
            out.width = header.width;
            out.height = header.height;
            out.mipmaps = header.mipmaps;
            out.format_name = expected_format == ImpostorTexConvFormat::R8
                ? "VK_FORMAT_R8_UNORM" : "VK_FORMAT_R8G8B8A8_UNORM";
            return true;
        }

        bool WriteSingleChannelTga(const OSString &path, const ImpostorChannelImage &image,
                                   AnsiString &message)
        {
            if (!image.IsValid())
            {
                message = "invalid depth image";
                return false;
            }
            imgfmt::TGAHeader header;
            if (!imgfmt::FillTGAHeader(&header, static_cast<uint16_t>(image.width),
                                       static_cast<uint16_t>(image.height), 1u, 8u))
            {
                message = "cannot build grayscale TGA header";
                return false;
            }
            io::OpenFileOutputStream fos(path, io::FileOpenMode::CreateTrunc);
            if (!fos)
            {
                message = "cannot open grayscale TGA output";
                return false;
            }
            if (!WriteAll(fos, &header, sizeof(header)))
            {
                message = "grayscale TGA header write failed";
                return false;
            }
            const size_t pixel_count = static_cast<size_t>(image.width) * image.height;
            ValueArray<uint8_t> gray;
            gray.Resize(static_cast<int>(pixel_count));
            for (size_t i = 0u; i < pixel_count; ++i)
                gray[i] = image.rgba[i * 4u + 0u];
            if (!WriteAll(fos, gray.GetData(), pixel_count))
            {
                message = "grayscale TGA pixel write failed";
                return false;
            }
            return true;
        }
    }

    bool RunImpostorTexConv(const ImpostorTexConvRequest &request,
                            const ImpostorTexConvOptions &options,
                            ImpostorTexConvResult &out)
    {
        out = ImpostorTexConvResult();
        if (request.input_image.IsEmpty() || request.output_base_path.IsEmpty())
        {
            FailTexConv(out, ImpostorTexConvStatus::InvalidInput, "input image or output base path is empty");
            return false;
        }
        if (!filesystem::FileExist(request.input_image) || filesystem::IsDirectory(request.input_image))
        {
            FailTexConv(out, ImpostorTexConvStatus::InvalidInput,
                        AnsiString("input image not found: ") + ToAnsiUtf8(request.input_image));
            return false;
        }
        AnsiString find_why;
        const OSString exe_path = FindTexConvExecutable(options.texconv_executable, find_why);
        if (exe_path.IsEmpty())
        {
            FailTexConv(out, ImpostorTexConvStatus::TexConvNotFound, find_why);
            return false;
        }
        if (!CheckTexConvRuntime(exe_path, find_why))
        {
            FailTexConv(out, ImpostorTexConvStatus::RuntimeMissing, find_why);
            return false;
        }

        const OSString parent = ParentDirectory(request.output_base_path);
        if (!parent.IsEmpty() && !filesystem::IsDirectory(parent))
        {
            if (filesystem::FileExist(parent) || !filesystem::MakePath(parent))
            {
                FailTexConv(out, ImpostorTexConvStatus::InvalidInput,
                            "cannot create output directory for TexConv");
                return false;
            }
        }

        static hgl::atom<uint32_t> g_texconv_seq{ 1u };
        const uint32_t seq = g_texconv_seq.fetch_add(1u);
        const OSString final_path = request.output_base_path + OS_TEXT(".Tex2D");
        OSString temp_base = request.output_base_path;
        temp_base += OS_TEXT(".texconv_tmp_");
        temp_base += OSString::numberOf(seq);
        const OSString temp_output = temp_base + OS_TEXT(".Tex2D");
        const OSString log_path = temp_base + OS_TEXT(".log");

        OSString args[5];
        int arg_count = 0;
        args[arg_count++] = OSString(OS_TEXT("/out:")) + temp_base;
        if (request.format == ImpostorTexConvFormat::R8)
        {
            args[arg_count++] = OSString(OS_TEXT("/gray"));
            args[arg_count++] = OSString(OS_TEXT("/discard_alpha"));
            args[arg_count++] = OSString(OS_TEXT("/R:R8"));
        }
        else
            args[arg_count++] = OSString(OS_TEXT("/RGBA:RGBA8"));
        args[arg_count++] = request.input_image;

        const TexConvRunResult run = RunTexConvProcess(exe_path, args, arg_count,
                                                       options.timeout_ms, log_path);
        out.log = run.log;
        if (run.status != TexConvRunStatus::Ok)
        {
            if (filesystem::FileExist(temp_output))
                filesystem::FileDelete(temp_output);
            if (run.status == TexConvRunStatus::Timeout)
                FailTexConv(out, ImpostorTexConvStatus::Timeout, run.message);
            else if (run.status == TexConvRunStatus::LaunchFailed
                  || run.status == TexConvRunStatus::IoFailed)
                FailTexConv(out, ImpostorTexConvStatus::RuntimeMissing, run.message);
            else
                FailTexConv(out, ImpostorTexConvStatus::ProcessFailed, run.message);
            return false;
        }
        if (!filesystem::FileExist(temp_output))
        {
            FailTexConv(out, ImpostorTexConvStatus::OutputMissing, "TexConv did not produce .Tex2D output");
            return false;
        }

        AnsiString validate_message;
        ImpostorTexConvResult temp_result;
        if (!ValidateTex2DFile(temp_output, request.format,
                               request.expected_width, request.expected_height, 1u,
                               temp_result, validate_message))
        {
            filesystem::FileDelete(temp_output);
            FailTexConv(out, ImpostorTexConvStatus::FormatMismatch, validate_message);
            return false;
        }

        if (filesystem::FileExist(final_path) && !filesystem::FileDelete(final_path))
        {
            filesystem::FileDelete(temp_output);
            FailTexConv(out, ImpostorTexConvStatus::ProcessFailed, "cannot replace existing Tex2D output");
            return false;
        }
        if (!filesystem::FileRename(final_path, temp_output))
        {
            filesystem::FileDelete(temp_output);
            FailTexConv(out, ImpostorTexConvStatus::ProcessFailed, "cannot commit Tex2D output");
            return false;
        }
        temp_result.status = ImpostorTexConvStatus::Ok;
        temp_result.message.Clear();
        temp_result.log = out.log;
        temp_result.output_path = ToAnsiUtf8(final_path);
        out = temp_result;
        return true;
    }

    bool ConvertImpostorDepthToR8WithTexConv(const ImpostorChannelImage &depth_image,
                                             const OSString &output_base_path,
                                             const ImpostorTexConvOptions &options,
                                             ImpostorTexConvResult &out)
    {
        out = ImpostorTexConvResult();
        if (!depth_image.IsValid() || output_base_path.IsEmpty())
        {
            FailTexConv(out, ImpostorTexConvStatus::InvalidInput, "depth image or output base path invalid");
            return false;
        }
        static hgl::atom<uint32_t> g_depth_seq{ 1u };
        OSString temp_input = output_base_path;
        temp_input += OS_TEXT(".r8_src_");
        temp_input += OSString::numberOf(g_depth_seq.fetch_add(1u));
        temp_input += OS_TEXT(".tga");

        AnsiString message;
        if (!WriteSingleChannelTga(temp_input, depth_image, message))
        {
            if (filesystem::FileExist(temp_input))
                filesystem::FileDelete(temp_input);
            FailTexConv(out, ImpostorTexConvStatus::InvalidInput, message);
            return false;
        }

        ImpostorTexConvRequest request;
        request.input_image = temp_input;
        request.format = ImpostorTexConvFormat::R8;
        request.output_base_path = output_base_path;
        request.expected_width = depth_image.width;
        request.expected_height = depth_image.height;
        const bool converted = RunImpostorTexConv(request, options, out);
        if (!options.keep_temporary_files && filesystem::FileExist(temp_input))
            filesystem::FileDelete(temp_input);
        if (!converted)
            return false;

        const size_t pixel_count = static_cast<size_t>(depth_image.width) * depth_image.height;
        if (static_cast<size_t>(out.level0_bytes.GetCount()) != pixel_count)
        {
            if (!out.output_path.IsEmpty())
                filesystem::FileDelete(ToOSString(out.output_path.c_str()));
            FailTexConv(out, ImpostorTexConvStatus::FormatMismatch, "R8 depth payload size mismatch");
            return false;
        }
        for (size_t i = 0u; i < pixel_count; ++i)
        {
            if (out.level0_bytes[i] != depth_image.rgba[i * 4u + 0u])
            {
                const AnsiString msg = "R8 depth bytes changed during conversion at pixel ";
                if (!out.output_path.IsEmpty())
                    filesystem::FileDelete(ToOSString(out.output_path.c_str()));
                FailTexConv(out, ImpostorTexConvStatus::FormatMismatch,
                            msg + AnsiString::numberOf(static_cast<uint32_t>(i)));
                return false;
            }
        }
        return true;
    }

    bool GenerateImpostorSemanticMipLevels(const ImpostorChannelImage &base,
                                           const ImpostorChannel channel,
                                           const ImpostorChannelImage *coverage_source,
                                           ManagedArray<ImpostorChannelImage> &out_levels,
                                           AnsiString &out_message)
    {
        out_levels.Clear();
        out_message.Clear();
        if (!base.IsValid() || base.width == 0u || base.height == 0u)
        {
            out_message = "base channel image invalid";
            return false;
        }
        if (coverage_source && (!coverage_source->IsValid()
            || coverage_source->width != base.width || coverage_source->height != base.height))
        {
            out_message = "coverage source dimensions do not match base image";
            return false;
        }

        ImpostorChannelImage *level0 = out_levels.Create();
        level0->width = base.width;
        level0->height = base.height;
        level0->rgba.Resize(base.rgba.GetCount());
        mem_copy(level0->rgba.GetData(), base.rgba.GetData(),
                 static_cast<size_t>(base.rgba.GetCount()));

        ValueArray<uint8_t> coverage_prev;
        if (coverage_source)
        {
            coverage_prev.Resize(base.rgba.GetCount() / 4);
            for (int i = 0; i < coverage_prev.GetCount(); ++i)
                coverage_prev[i] = coverage_source->rgba[i * 4 + 3];
        }

        uint32_t width = base.width;
        uint32_t height = base.height;
        const ImpostorChannelImage *prev = level0;
        while (width > 1u || height > 1u)
        {
            const uint32_t new_w = width > 1u ? (width >> 1u) : 1u;
            const uint32_t new_h = height > 1u ? (height >> 1u) : 1u;
            ImpostorChannelImage *dst = out_levels.Create();
            dst->width = new_w;
            dst->height = new_h;
            dst->rgba.Resize(static_cast<int>(new_w * new_h * 4u));
            mem_zero(dst->rgba.GetData(), static_cast<size_t>(dst->rgba.GetCount()));
            ValueArray<uint8_t> coverage_next;
            if (coverage_source)
            {
                coverage_next.Resize(static_cast<int>(new_w * new_h));
                mem_zero(coverage_next.GetData(), static_cast<size_t>(coverage_next.GetCount()));
            }

            for (uint32_t y = 0u; y < new_h; ++y)
            {
                const uint32_t sy0 = (y * height) / new_h;
                const uint32_t sy1 = ((y + 1u) * height) / new_h;
                for (uint32_t x = 0u; x < new_w; ++x)
                {
                    const uint32_t sx0 = (x * width) / new_w;
                    const uint32_t sx1 = ((x + 1u) * width) / new_w;
                    const float inv_taps = 1.0f
                        / static_cast<float>((sx1 - sx0) * (sy1 - sy0));
                    float weight_sum = 0.0f;
                    float color_sum[3] = { 0.0f, 0.0f, 0.0f };
                    float normal_sum[3] = { 0.0f, 0.0f, 0.0f };
                    float fresnel_sum = 0.0f;
                    float total_coverage = 0.0f;
                    for (uint32_t iy = sy0; iy < sy1; ++iy)
                    {
                        for (uint32_t ix = sx0; ix < sx1; ++ix)
                        {
                            const uint8_t *src = prev->rgba.GetData()
                                + (static_cast<size_t>(iy) * width + ix) * 4u;
                            float coverage = 1.0f;
                            if (channel == ImpostorChannel::ShadedColor
                             || channel == ImpostorChannel::BaseColor
                             || channel == ImpostorChannel::Normal)
                                coverage = static_cast<float>(src[3]) / 255.0f;
                            else if (channel == ImpostorChannel::Depth)
                                coverage = static_cast<float>(src[1]) / 255.0f;
                            else if (coverage_source)
                                coverage = static_cast<float>(
                                    coverage_prev[static_cast<int>(iy * width + ix)]) / 255.0f;
                            if (coverage <= 0.0f)
                                continue;
                            total_coverage += coverage;
                            weight_sum += coverage;
                            if (channel == ImpostorChannel::Normal)
                            {
                                const float nx = static_cast<float>(src[0]) / 127.5f - 1.0f;
                                const float ny = static_cast<float>(src[1]) / 127.5f - 1.0f;
                                const float nz = static_cast<float>(src[2]) / 127.5f - 1.0f;
                                normal_sum[0] += nx * coverage;
                                normal_sum[1] += ny * coverage;
                                normal_sum[2] += nz * coverage;
                            }
                            else
                            {
                                color_sum[0] += static_cast<float>(src[0]) * coverage;
                                color_sum[1] += static_cast<float>(src[1]) * coverage;
                                color_sum[2] += static_cast<float>(src[2]) * coverage;
                                if (channel == ImpostorChannel::Emissive)
                                    fresnel_sum += static_cast<float>(src[3]) * coverage;
                            }
                        }
                    }

                    uint8_t *out = dst->rgba.GetData()
                        + (static_cast<size_t>(y) * new_w + x) * 4u;
                    if (weight_sum <= 1.0e-6f)
                    {
                        out[0] = out[1] = out[2] = out[3] = 0u;
                        continue;
                    }
                    const float coverage_ratio = total_coverage * inv_taps;
                    if (coverage_source)
                        coverage_next[static_cast<int>(y * new_w + x)] = RoundByte(coverage_ratio * 255.0f);
                    if (channel == ImpostorChannel::Normal)
                    {
                        float nx = normal_sum[0] / weight_sum;
                        float ny = normal_sum[1] / weight_sum;
                        float nz = normal_sum[2] / weight_sum;
                        const float len = glm::length(glm::vec3(nx, ny, nz));
                        if (len > 1.0e-6f)
                        {
                            nx /= len; ny /= len; nz /= len;
                        }
                        else
                        {
                            nx = 0.0f; ny = 0.0f; nz = 1.0f;
                        }
                        out[0] = RoundByte((nx * 0.5f + 0.5f) * 255.0f);
                        out[1] = RoundByte((ny * 0.5f + 0.5f) * 255.0f);
                        out[2] = RoundByte((nz * 0.5f + 0.5f) * 255.0f);
                        out[3] = RoundByte(coverage_ratio * 255.0f);
                    }
                    else if (channel == ImpostorChannel::Depth)
                    {
                        out[0] = RoundByte(color_sum[0] / weight_sum);
                        out[1] = RoundByte(coverage_ratio * 255.0f);
                        out[2] = 0u;
                        out[3] = 255u;
                    }
                    else if (channel == ImpostorChannel::Material)
                    {
                        out[0] = RoundByte(color_sum[0] / weight_sum);
                        out[1] = RoundByte(color_sum[1] / weight_sum);
                        out[2] = RoundByte(color_sum[2] / weight_sum);
                        out[3] = 255u;
                    }
                    else if (channel == ImpostorChannel::Emissive)
                    {
                        out[0] = RoundByte(color_sum[0] / weight_sum);
                        out[1] = RoundByte(color_sum[1] / weight_sum);
                        out[2] = RoundByte(color_sum[2] / weight_sum);
                        out[3] = RoundByte(fresnel_sum / weight_sum);
                    }
                    else
                    {
                        out[0] = RoundByte(color_sum[0] / weight_sum);
                        out[1] = RoundByte(color_sum[1] / weight_sum);
                        out[2] = RoundByte(color_sum[2] / weight_sum);
                        out[3] = RoundByte(coverage_ratio * 255.0f);
                    }
                }
            }
            prev = dst;
            width = new_w;
            height = new_h;
            if (coverage_source)
                coverage_prev = coverage_next;
        }
        return true;
    }

    bool WriteImpostorSemanticMipTex2D(const OSString &output_path,
                                       const ImpostorChannelImage &base,
                                       ImpostorChannel channel,
                                       const ImpostorChannelImage *coverage_source,
                                       ImpostorTexConvResult &out)
    {
        out = ImpostorTexConvResult();
        if (output_path.IsEmpty() || !base.IsValid())
        {
            FailTexConv(out, ImpostorTexConvStatus::InvalidInput, "semantic mip output path or base image invalid");
            return false;
        }
        const OSString parent = ParentDirectory(output_path);
        if (!parent.IsEmpty() && !filesystem::IsDirectory(parent))
        {
            if (filesystem::FileExist(parent) || !filesystem::MakePath(parent))
            {
                FailTexConv(out, ImpostorTexConvStatus::InvalidInput, "cannot create semantic mip output directory");
                return false;
            }
        }
        ManagedArray<ImpostorChannelImage> levels;
        AnsiString message;
        if (!GenerateImpostorSemanticMipLevels(base, channel, coverage_source, levels, message))
        {
            FailTexConv(out, ImpostorTexConvStatus::InvalidInput, message);
            return false;
        }
        const uint32_t level_count = static_cast<uint32_t>(levels.GetCount());
        if (level_count == 0u || level_count > 255u)
        {
            FailTexConv(out, ImpostorTexConvStatus::InvalidInput, "invalid semantic mip level count");
            return false;
        }
        const bool pow2 = (base.width & (base.width - 1u)) == 0u
                       && (base.height & (base.height - 1u)) == 0u;
        if (!pow2)
        {
            FailTexConv(out, ImpostorTexConvStatus::InvalidInput,
                        "semantic mip Tex2D requires power-of-two dimensions");
            return false;
        }
        const ImpostorTexConvFormat format = channel == ImpostorChannel::Depth
            ? ImpostorTexConvFormat::R8 : ImpostorTexConvFormat::RGBA8;
        TextureFileHeader header;
        InitTex2DHeader(header, base.width, base.height, level_count, format);

        {
            io::OpenFileOutputStream fos(output_path, io::FileOpenMode::CreateTrunc);
            if (!fos || !WriteAll(fos, &header, sizeof(header)))
            {
                if (filesystem::FileExist(output_path))
                    filesystem::FileDelete(output_path);
                FailTexConv(out, ImpostorTexConvStatus::IoFailed, "cannot write semantic mip Tex2D header");
                return false;
            }
            for (uint32_t i = 0u; i < level_count; ++i)
            {
                const ImpostorChannelImage *level = levels[static_cast<int>(i)];
                if (!level || !level->IsValid())
                {
                    if (filesystem::FileExist(output_path))
                        filesystem::FileDelete(output_path);
                    FailTexConv(out, ImpostorTexConvStatus::InvalidInput, "semantic mip level invalid");
                    return false;
                }
                const size_t count = static_cast<size_t>(level->width) * level->height;
                size_t payload_bytes = 0u;
                if (format == ImpostorTexConvFormat::R8)
                {
                    ValueArray<uint8_t> r;
                    r.Resize(static_cast<int>(count));
                    for (size_t p = 0u; p < count; ++p)
                        r[static_cast<int>(p)] = level->rgba[p * 4u + 0u];
                    payload_bytes = count;
                    if (!WriteAll(fos, r.GetData(), payload_bytes))
                    {
                        if (filesystem::FileExist(output_path))
                            filesystem::FileDelete(output_path);
                        FailTexConv(out, ImpostorTexConvStatus::IoFailed, "semantic mip R8 payload write failed");
                        return false;
                    }
                }
                else
                {
                    payload_bytes = static_cast<size_t>(level->rgba.GetCount());
                    if (!WriteAll(fos, level->rgba.GetData(), payload_bytes))
                    {
                        if (filesystem::FileExist(output_path))
                            filesystem::FileDelete(output_path);
                        FailTexConv(out, ImpostorTexConvStatus::IoFailed, "semantic mip RGBA8 payload write failed");
                        return false;
                    }
                }
                // 引擎 ComputeMipmapBytes2D 对小于 8 字节的 mip level 按 8 字节计。
                if (payload_bytes < 8u)
                {
                    const uint8_t zero_pad[8] = {};
                    if (!WriteAll(fos, zero_pad, 8u - payload_bytes))
                    {
                        if (filesystem::FileExist(output_path))
                            filesystem::FileDelete(output_path);
                        FailTexConv(out, ImpostorTexConvStatus::IoFailed, "semantic mip padding write failed");
                        return false;
                    }
                }
            }
        }

        AnsiString validate_message;
        ImpostorTexConvResult verified;
        if (!ValidateTex2DFile(output_path, format, base.width, base.height, level_count,
                               verified, validate_message))
        {
            if (filesystem::FileExist(output_path))
                filesystem::FileDelete(output_path);
            FailTexConv(out, ImpostorTexConvStatus::FormatMismatch, validate_message);
            return false;
        }
        verified.status = ImpostorTexConvStatus::Ok;
        verified.output_path = ToAnsiUtf8(output_path);
        out = verified;
        return true;
    }
}
