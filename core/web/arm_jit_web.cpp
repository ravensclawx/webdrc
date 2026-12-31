#include "cpu/arm926/jit.h"
#include "cpu/arm926/arm926.h"

namespace cpu {

struct ArmJit::State {};

std::unique_ptr<ArmJit> ArmJit::Create(bool, size_t, const char*, AfterIoFn, uint32_t) {
    return std::unique_ptr<ArmJit>(new ArmJit(nullptr));
}

ArmJit::ArmJit(std::unique_ptr<State> st) : st_(std::move(st)) {}
ArmJit::~ArmJit() = default;

bool ArmJit::Ok() const { return false; }

uint32_t ArmJit::Run(Arm926& cpu, uint32_t budget, uint32_t idlePc) {
    uint32_t done = 0;
    while (done < budget && !cpu.waiting) {
        if (idlePc && cpu.r[15] == idlePc) break;
        cpu.Step();
        done++;
    }
    return done;
}

void ArmJit::FlushAll(const char*) {}
void ArmJit::PrintStats() {}
uint64_t ArmJit::CompileNanos() const { return 0; }
uint64_t ArmJit::Flushes() const { return 0; }
uint64_t ArmJit::Compiled() const { return 0; }

} // namespace cpu
