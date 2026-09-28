#ifndef PS2RECOMP_CONTROL_FLOW_ANALYZER_H
#define PS2RECOMP_CONTROL_FLOW_ANALYZER_H

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace ps2recomp
{
    struct Function;
    struct Instruction;
    struct Section;
    class RecompilerReporter;

    struct ControlFlowAnalysisResult
    {
        std::unordered_set<uint32_t> entryPoints;
        std::unordered_set<uint32_t> externalEntryPoints;
        std::unordered_set<uint32_t> resumeEntryPoints;
        std::unordered_set<uint32_t> indirectFallbackEntryPoints;
        std::unordered_map<uint32_t, std::vector<uint32_t>> jumpTableTargets;
        // Backward branches that close a spin-wait loop (isSpinWaitLoop), by branch address.
        std::unordered_set<uint32_t> spinWaitBranches;
    };

    class ControlFlowAnalyzer
    {
    public:
        ControlFlowAnalyzer(const std::vector<Section> &sections,
                            const std::unordered_map<uint32_t, std::vector<uint32_t>> &configuredJumpTableTargetsByAddress,
                            RecompilerReporter *reporter);

        ControlFlowAnalysisResult analyze(const Function &function,
                                          const std::vector<Instruction> &instructions,
                                          const std::vector<Function> *allFunctions = nullptr) const;

        // An unresolved JALR makes every instruction of its function a labelled, runtime-registered
        // entry by default, as an unresolved JR does. A JALR is a CALL, though: it returns to +8
        // (always a resume entry) and its target is another function's start in compiled code, so
        // a game can turn this off (`jalr_indirect_fallback = false`) - a label per instruction keeps
        // the C++ compiler from carrying anything in registers across guest instructions.
        void setJalrIndirectFallback(bool enabled) { m_jalrIndirectFallback = enabled; }

    private:
        const std::vector<Section> &m_sections;
        const std::unordered_map<uint32_t, std::vector<uint32_t>> &m_configJumpTableTargetsByAddress;
        RecompilerReporter *m_reporter = nullptr;
        bool m_jalrIndirectFallback = true;
    };
}

#endif // PS2RECOMP_CONTROL_FLOW_ANALYZER_H
