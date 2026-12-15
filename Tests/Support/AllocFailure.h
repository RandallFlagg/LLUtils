#pragma once

namespace LLUtils::TestSupport
{
    // Arms allocation failure: the (afterAllocations + 1)-th subsequent allocation returns
    // null / throws std::bad_alloc, then allocation automatically disarms. Linux test
    // binaries only; a no-op elsewhere.
    void ArmAllocationFailure(long afterAllocations);
    void DisarmAllocationFailure();

    struct AllocationFailureScope
    {
        explicit AllocationFailureScope(long afterAllocations) { ArmAllocationFailure(afterAllocations); }
        ~AllocationFailureScope() { DisarmAllocationFailure(); }
        AllocationFailureScope(const AllocationFailureScope&)            = delete;
        AllocationFailureScope& operator=(const AllocationFailureScope&) = delete;
    };
}  // namespace LLUtils::TestSupport
