#include "ps2recomp/register_cache_pass.h"

#include <array>
#include <cctype>
#include <vector>

namespace ps2recomp
{
    namespace
    {
        // Calls that take ctx but never write a guest GPR: the memory slow paths, COP0 Count, the LL
        // bit, register reads, VU0 microprograms, the EE checkpoints (which either return false having
        // changed nothing, or unwind).
        constexpr std::array<std::string_view, 18> kReadOnlyCalls = {
            "runtime->Load8", "runtime->Load16", "runtime->Load32", "runtime->Load64", "runtime->Load128",
            "runtime->Store8", "runtime->Store16", "runtime->Store32", "runtime->Store64", "runtime->Store128",
            "runtime->readCop0Count", "runtime->clearLLBit", "getRegU32", "runtime->executeVU0Microprogram",
            "runtime->eeCheckpointDue", "runtime->eeSpinCheckpoint", "runtime->kickGifDmaChainFromMMIO",
            "runtime->vu0StartMicroProgram",
        };

        constexpr std::string_view kSignaturePrefix = "void ";
        constexpr std::string_view kSignatureSuffix = "(uint8_t* rdram, R5900Context* ctx, PS2Runtime *runtime) {";

        bool isIdentifierStart(char c)
        {
            return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
        }

        // The characters of a call target as the generated code writes them: a name, a member access
        // (runtime->x), a qualified name (ps2_stubs::x).
        bool isCallNameChar(char c)
        {
            return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == ':' || c == '>' || c == '.' || c == '-';
        }

        std::string_view trim(std::string_view s)
        {
            size_t begin = 0;
            while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin])))
                ++begin;
            size_t end = s.size();
            while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1])))
                --end;
            return s.substr(begin, end - begin);
        }

        std::string_view indentOf(std::string_view line)
        {
            size_t n = 0;
            while (n < line.size() && (line[n] == ' ' || line[n] == '\t'))
                ++n;
            return line.substr(0, n);
        }

        bool endsWithBrace(std::string_view line)
        {
            const std::string_view t = trim(line);
            return !t.empty() && t.back() == '{';
        }

        bool isFunctionSignature(std::string_view line)
        {
            if (!line.starts_with(kSignaturePrefix) || !line.ends_with(kSignatureSuffix))
                return false;
            const std::string_view name =
                line.substr(kSignaturePrefix.size(), line.size() - kSignaturePrefix.size() - kSignatureSuffix.size());
            if (name.empty() || !isIdentifierStart(name.front()))
                return false;
            for (char c : name)
            {
                if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_')
                    return false;
            }
            return true;
        }

        // A macro: every letter upper case (GPR_U32, WRITE32, SET_GPR_S32...).
        bool isMacroName(std::string_view name)
        {
            bool cased = false;
            for (char c : name)
            {
                if (std::islower(static_cast<unsigned char>(c)))
                    return false;
                if (std::isupper(static_cast<unsigned char>(c)))
                    cased = true;
            }
            return cased;
        }

        bool isReadOnlyCall(std::string_view name)
        {
            for (std::string_view known : kReadOnlyCalls)
            {
                if (name == known)
                    return true;
            }
            return false;
        }

        bool isGeneratedFunctionName(std::string_view name)
        {
            return name.starts_with("sub_") || name.starts_with("func_") || name.starts_with("def_") ||
                   name.starts_with("Errorfunc_");
        }

        // Every `name(ctx...` / `name(rdram, ctx...` call on the line, as `name`.
        std::vector<std::string_view> ctxCalls(std::string_view line)
        {
            std::vector<std::string_view> names;
            size_t at = 0;
            while ((at = line.find("ctx", at)) != std::string_view::npos)
            {
                const size_t after = at + 3;
                const bool argumentEnds = after < line.size() && (line[after] == ',' || line[after] == ')');
                size_t open = std::string_view::npos;
                if (argumentEnds)
                {
                    if (at >= 1 && line[at - 1] == '(')
                        open = at - 1;
                    else if (at >= 8 && line.substr(at - 8, 8) == "(rdram, ")
                        open = at - 8;
                }
                if (open != std::string_view::npos && open > 0)
                {
                    size_t begin = open;
                    while (begin > 0 && isCallNameChar(line[begin - 1]))
                        --begin;
                    while (begin < open && !isIdentifierStart(line[begin]))
                        ++begin;
                    if (begin < open)
                        names.push_back(line.substr(begin, open - begin));
                }
                at = after;
            }
            return names;
        }

        bool needsReload(std::string_view line)
        {
            const std::string_view t = trim(line);
            if (t.starts_with("//") || t.starts_with("#"))
                return false;
            const bool returnsAfter = line.find("return;") != std::string_view::npos;
            for (std::string_view name : ctxCalls(line))
            {
                if (isMacroName(name) || isReadOnlyCall(name))
                    continue;
                if (isGeneratedFunctionName(name) && returnsAfter)
                    continue; // a tail jump to another generated function
                return true;
            }
            return false;
        }
    }

    std::string applyRegisterCache(std::string_view code, bool addInclude)
    {
        std::vector<std::string_view> lines;
        size_t start = 0;
        while (true)
        {
            const size_t end = code.find('\n', start);
            if (end == std::string_view::npos)
            {
                lines.push_back(code.substr(start));
                break;
            }
            lines.push_back(code.substr(start, end - start));
            start = end + 1;
        }

        std::string out;
        out.reserve(code.size() + code.size() / 8u);
        bool first = true;
        auto emit = [&](std::string_view text)
        {
            if (!first)
                out += '\n';
            out.append(text);
            first = false;
        };
        auto emitReload = [&](std::string_view indent)
        {
            if (!first)
                out += '\n';
            out.append(indent);
            out.append("PS2RC_RELOAD();");
            first = false;
        };

        // The include goes right above the function (its "// Function:" comment, or the signature of a
        // stub file): below every other include, and outside the lines the hand-edit patches anchor on.
        bool included = !addInclude;
        for (size_t i = 0; i < lines.size(); ++i)
        {
            const std::string_view line = lines[i];
            if (!included && (line.starts_with("// Function:") || isFunctionSignature(line)))
            {
                emit("#include \"ps2_regcache.h\"");
                emit("");
                included = true;
            }
            emit(line);
            if (isFunctionSignature(line))
            {
                emit("    PS2RC_ENTER();");
                continue;
            }
            if (line.find("runtime->dispatchGuestBranch(") != std::string_view::npos && endsWithBrace(line))
            {
                // if (!runtime->dispatchGuestBranch(...)) { return; }: reload after the block
                size_t j = i + 1;
                while (j < lines.size() && trim(lines[j]) != "}")
                {
                    emit(lines[j]);
                    ++j;
                }
                if (j < lines.size())
                    emit(lines[j]);
                emitReload(indentOf(line));
                i = j;
                continue;
            }
            if (needsReload(line) && !endsWithBrace(line))
                emitReload(indentOf(line));
        }
        return out;
    }
}
