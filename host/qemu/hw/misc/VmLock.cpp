// Copyright 2016 The Android Open Source Project
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "VmLock.h"

#include <type_traits>

extern "C" {
#include "goldfish_pipe_shim.h"
}  // extern "C"

namespace qemu2 {

void VmLock::lock() {
    qemu_mutex_lock_iothread();
}

void VmLock::unlock() {
    qemu_mutex_unlock_iothread();
}

bool VmLock::isLockedBySelf() const {
    return qemu_mutex_iothread_locked();
}

}  // namespace qemu2

/* P0 local: base-class statics + destructor (aemu host-common declares but
 * doesn't build them). Global instance management. */
namespace android {

static VmLock* sVmLockInstance = nullptr;

VmLock::~VmLock() {}

VmLock* VmLock::get() {
    if (!sVmLockInstance) {
        sVmLockInstance = new VmLock();
    }
    return sVmLockInstance;
}

bool VmLock::hasInstance() {
    return sVmLockInstance != nullptr;
}

VmLock* VmLock::set(VmLock* vmLock) {
    if (!vmLock) {
        vmLock = new VmLock();
    }
    VmLock* prev = sVmLockInstance;
    sVmLockInstance = vmLock;
    return prev;
}

}  // namespace android
