// Copyright 2015 The Android Open Source Project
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

/* P0 local: protobuf-free QemuFileStream implementation (see header note).
 * read/write forward to QEMUFile; the official version also tracks a protobuf
 * Snapshot (qemu_file_get_pb) which P0 does not use. */

#ifdef _MSC_VER
#include "clangcl-prelude.h"  /* P0: winsock2.h before any windows.h */
#endif
#include "android-qemu2-glue/base/files/QemuFileStream.h"

extern "C" {
#include "goldfish_pipe_shim.h"
}

namespace android {
namespace qemu {

QemuFileStream::QemuFileStream(QEMUFile* file) : mFile(file) {}

QemuFileStream::~QemuFileStream() {}

ssize_t QemuFileStream::read(void* buffer, size_t len) {
    return static_cast<ssize_t>(
            qemu_get_buffer(mFile, static_cast<uint8_t*>(buffer), len));
}

ssize_t QemuFileStream::write(const void* buffer, size_t len) {
    qemu_put_buffer(mFile, static_cast<const uint8_t*>(buffer), len);
    // There is no way to know if all could be written, so always
    // return success here.
    return static_cast<ssize_t>(len);
}

}  // namespace qemu
}  // namespace android