#pragma once

// Semantic byte carriers for shader sources, root-relative include paths and
// shader identifiers. These types deliberately do not convert implicitly to
// AnsiString / const char*: callers choose at the boundary whether they need
// a length-preserving copy, a view, or a NUL-terminated ABI pointer.

#include <hgl/type/String.h>
#include <hgl/shader/RootIncludePath.h>

namespace hgl::shader
{
    namespace detail
    {
        inline int CompareBytes(const char *lhs, const int lhs_length, const char *rhs, const int rhs_length)
        {
            const int common_length = lhs_length < rhs_length ? lhs_length : rhs_length;
            for (int i = 0; i < common_length; ++i)
            {
                const unsigned char lhs_byte = static_cast<unsigned char>(lhs[i]);
                const unsigned char rhs_byte = static_cast<unsigned char>(rhs[i]);
                if (lhs_byte != rhs_byte)
                    return lhs_byte < rhs_byte ? -1 : 1;
            }
            return (lhs_length > rhs_length) - (lhs_length < rhs_length);
        }

        inline int TextLength(const char *text)
        {
            int length = 0;
            while (text[length])
                ++length;
            return length;
        }
    }

    /** Non-owning shader source view. Length is authoritative; NUL is data. */
    class ShaderSourceView
    {
        const char *data_ = nullptr;
        int length_ = 0;

    public:
        constexpr ShaderSourceView() = default;

        ShaderSourceView(const char *data, const int length)
            : data_(data && length > 0 ? data : nullptr)
            , length_(data && length > 0 ? length : 0)
        {
        }

        const char *Data() const { return data_; }
        int Length() const { return length_; }
        bool IsEmpty() const { return length_ == 0; }
        explicit operator bool() const { return length_ > 0; }

        int Compare(const ShaderSourceView &rhs) const
        {
            return detail::CompareBytes(data_, length_, rhs.data_, rhs.length_);
        }

        bool operator==(const ShaderSourceView &rhs) const { return Compare(rhs) == 0; }
        bool operator!=(const ShaderSourceView &rhs) const { return Compare(rhs) != 0; }
    };

    /** Owning shader source bytes. Embedded NUL bytes are preserved. */
    class ShaderSource
    {
        AnsiString bytes_;

    public:
        ShaderSource() = default;
        ShaderSource(const ShaderSource &) = default;
        ShaderSource(ShaderSource &&rhs) noexcept : bytes_(static_cast<AnsiString &&>(rhs.bytes_)) {}
        ShaderSource &operator=(const ShaderSource &) = default;
        ShaderSource &operator=(ShaderSource &&rhs) noexcept
        {
            if (this != &rhs)
                bytes_ = static_cast<AnsiString &&>(rhs.bytes_);
            return *this;
        }

        bool Assign(const char *data, const int length)
        {
            if (!data || length <= 0)
            {
                bytes_.Clear();
                return length == 0 && data != nullptr;
            }
            AnsiString copy;
            if (!copy.Insert(0, data, length))
            {
                bytes_.Clear();
                return false;
            }
            bytes_ = copy;
            return true;
        }

        bool Assign(const ShaderSourceView view) { return Assign(view.Data(), view.Length()); }

        bool Assign(const char *text)
        {
            if (!text)
            {
                bytes_.Clear();
                return false;
            }
            return Assign(text, detail::TextLength(text));
        }

        void Clear() { bytes_.Clear(); }
        const char *Data() const { return bytes_.c_str(); }
        const char *c_str() const { return bytes_.c_str(); }
        int Length() const { return bytes_.Length(); }
        bool IsEmpty() const { return bytes_.Length() == 0; }
        ShaderSourceView View() const { return ShaderSourceView(bytes_.c_str(), bytes_.Length()); }

        bool ContainsNul() const
        {
            const int length = bytes_.Length();
            for (int i = 0; i < length; ++i)
                if (bytes_[i] == '\0')
                    return true;
            return false;
        }

        // Raw compiler APIs take NUL-terminated strings; reject ambiguity there.
        bool IsAbiSafe() const { return !ContainsNul(); }

        AnsiString ToAnsiString() const { return bytes_; }

        int Compare(const ShaderSourceView &rhs) const { return View().Compare(rhs); }
        bool operator==(const ShaderSourceView &rhs) const { return Compare(rhs) == 0; }
        bool operator!=(const ShaderSourceView &rhs) const { return Compare(rhs) != 0; }
        bool operator==(const ShaderSource &rhs) const { return Compare(rhs.View()) == 0; }
        bool operator!=(const ShaderSource &rhs) const { return Compare(rhs.View()) != 0; }
    };

    /**
     * Ownership-checked root-relative shader include path.
     * Rejects absolute paths, drive/colon syntax, root escapes, embedded NUL
     * and the generated/ partition (checked after normalization).
     */
    class ShaderIncludePath
    {
        AnsiString path_;

    public:
        ShaderIncludePath() = default;
        ShaderIncludePath(const ShaderIncludePath &) = default;
        ShaderIncludePath(ShaderIncludePath &&rhs) noexcept : path_(static_cast<AnsiString &&>(rhs.path_)) {}
        ShaderIncludePath &operator=(const ShaderIncludePath &) = default;
        ShaderIncludePath &operator=(ShaderIncludePath &&rhs) noexcept
        {
            if (this != &rhs)
                path_ = static_cast<AnsiString &&>(rhs.path_);
            return *this;
        }

        static bool HasEmbeddedNul(const char *data, const int length)
        {
            for (int i = 0; i < length; ++i)
                if (data[i] == '\0')
                    return true;
            return false;
        }

        bool Assign(const char *data, const int length)
        {
            if (!data || length <= 0 || HasEmbeddedNul(data, length))
            {
                path_.Clear();
                return false;
            }

            AnsiString normalized;
            if (!normalized.Insert(0, data, length))
            {
                path_.Clear();
                return false;
            }

            char *const buffer = normalized.c_str();
            if (!NormalizeRootIncludePath(buffer))
            {
                path_.Clear();
                return false;
            }

            const int normalized_length = detail::TextLength(buffer);
            if (normalized_length <= 0 || normalized_length > normalized.Length() || HasGeneratedPrefix(buffer))
            {
                path_.Clear();
                return false;
            }
            normalized.Resize(normalized_length);

            path_ = normalized;
            return true;
        }

        bool Assign(const char *text)
        {
            return text && text[0] ? Assign(text, detail::TextLength(text)) : false;
        }

        static bool TryCreate(const char *data, const int length, ShaderIncludePath &out_path)
        {
            return out_path.Assign(data, length);
        }

        void Clear() { path_.Clear(); }
        const char *Data() const { return path_.c_str(); }
        const char *c_str() const { return path_.c_str(); }
        int Length() const { return path_.Length(); }
        bool IsEmpty() const { return path_.Length() == 0; }
        explicit operator bool() const { return path_.Length() > 0; }

        AnsiString ToAnsiString() const { return path_; }

        int Compare(const ShaderIncludePath &rhs) const
        {
            return detail::CompareBytes(path_.c_str(), path_.Length(), rhs.path_.c_str(), rhs.path_.Length());
        }

        int Compare(const AnsiString &rhs) const
        {
            return detail::CompareBytes(path_.c_str(), path_.Length(), rhs.c_str(), rhs.Length());
        }

        bool operator==(const ShaderIncludePath &rhs) const { return Compare(rhs) == 0; }
        bool operator!=(const ShaderIncludePath &rhs) const { return Compare(rhs) != 0; }
    };

    /** Non-owning shader identifier view. Comparison is length-delimited. */
    class ShaderIdentifierView
    {
        const char *data_ = nullptr;
        int length_ = 0;

    public:
        constexpr ShaderIdentifierView() = default;

        ShaderIdentifierView(const char *data, const int length)
            : data_(data && length > 0 ? data : nullptr)
            , length_(data && length > 0 ? length : 0)
        {
        }

        const char *Data() const { return data_; }
        int Length() const { return length_; }
        bool IsEmpty() const { return length_ == 0; }
        explicit operator bool() const { return length_ > 0; }

        int Compare(const ShaderIdentifierView &rhs) const
        {
            return detail::CompareBytes(data_, length_, rhs.data_, rhs.length_);
        }

        bool operator==(const ShaderIdentifierView &rhs) const { return Compare(rhs) == 0; }
        bool operator!=(const ShaderIdentifierView &rhs) const { return Compare(rhs) != 0; }
    };

    /**
     * Owning shader symbol name (module, dependency, resource or sampler name).
     * Rejects empty values and embedded NUL; imposes no character-set grammar.
     */
    class ShaderIdentifier
    {
        AnsiString name_;

    public:
        ShaderIdentifier() = default;
        ShaderIdentifier(const ShaderIdentifier &) = default;
        ShaderIdentifier(ShaderIdentifier &&rhs) noexcept : name_(static_cast<AnsiString &&>(rhs.name_)) {}
        ShaderIdentifier &operator=(const ShaderIdentifier &) = default;
        ShaderIdentifier &operator=(ShaderIdentifier &&rhs) noexcept
        {
            if (this != &rhs)
                name_ = static_cast<AnsiString &&>(rhs.name_);
            return *this;
        }

        static bool HasEmbeddedNul(const char *data, const int length)
        {
            for (int i = 0; i < length; ++i)
                if (data[i] == '\0')
                    return true;
            return false;
        }

        bool Assign(const char *data, const int length)
        {
            if (!data || length <= 0 || HasEmbeddedNul(data, length))
            {
                name_.Clear();
                return false;
            }

            AnsiString copy;
            if (!copy.Insert(0, data, length))
            {
                name_.Clear();
                return false;
            }
            name_ = copy;
            return true;
        }

        bool Assign(const char *text)
        {
            return text && text[0] ? Assign(text, detail::TextLength(text)) : false;
        }

        bool Assign(const ShaderIdentifierView view) { return Assign(view.Data(), view.Length()); }

        static bool TryCreate(const char *data, const int length, ShaderIdentifier &out_identifier)
        {
            return out_identifier.Assign(data, length);
        }

        void Clear() { name_.Clear(); }
        const char *Data() const { return name_.c_str(); }
        const char *c_str() const { return name_.c_str(); }
        int Length() const { return name_.Length(); }
        bool IsEmpty() const { return name_.Length() == 0; }
        ShaderIdentifierView View() const { return ShaderIdentifierView(name_.c_str(), name_.Length()); }

        AnsiString ToAnsiString() const { return name_; }

        int Compare(const ShaderIdentifierView &rhs) const { return View().Compare(rhs); }
        bool operator==(const ShaderIdentifierView &rhs) const { return Compare(rhs) == 0; }
        bool operator!=(const ShaderIdentifierView &rhs) const { return Compare(rhs) != 0; }
        bool operator==(const ShaderIdentifier &rhs) const { return Compare(rhs.View()) == 0; }
        bool operator!=(const ShaderIdentifier &rhs) const { return Compare(rhs.View()) != 0; }
    };
}
