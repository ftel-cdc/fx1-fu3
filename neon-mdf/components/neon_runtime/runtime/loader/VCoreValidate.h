#pragma once
// Structural check of the VCORE_* records of one parsed model (core/NPU_ISA.h, ISA 1.23). Separate
// from ModelLoader so host tests can call it on hand-built models.
#include "NPUModel.h"
#include <string>

/// Checks: exact record sizes; buffer space / access / tensor index; event ids; no re-launch of a
/// pending event; every VCORE_WAIT names a pending event; every evented launch is retired by a later
/// VCORE_WAIT / VCORE_BARRIER; no VCORE op inside a LOOP_BEGIN / LOOP_END body.
/// Returns true for models without VCORE ops. On failure *error (when given) says why.
bool neonValidateVCoreOps(const NPUModel& model, std::string* error);
