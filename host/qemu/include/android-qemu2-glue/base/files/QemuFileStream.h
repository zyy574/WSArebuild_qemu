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

/* P0 local: protobuf-free QemuFileStream. The official version pulls in
 * emulator_compatible.pb.h + google/protobuf/any.pb.h (protobuf) only for the
 * snapshot/migration protobuf message. P0 boot never snapshots, so the protobuf
 * member/getProtobuf are dropped. read/write still forward to QEMUFile.
 * Official original restorable: H:\WSA-Rebuild-Backups\QemuFileStream.official\ */

#pragma once

#include "aemu/base/Compiler.h"
#include "aemu/base/files/Stream.h"

struct QEMUFile;

namespace android {
namespace qemu {

// A simple wrapper around QEMUFile* that implements the android::base::Stream
// interface. Note that the instance doesn't own the QEMUFile*, i.e. the
// destructor will never close it.
class QemuFileStream : public android::base::Stream {
public:
    explicit QemuFileStream(QEMUFile* file);
    virtual ~QemuFileStream();

    virtual ssize_t read(void* buffer, size_t len);
    virtual ssize_t write(const void* buffer, size_t len);

    QEMUFile* file() const { return mFile; }

private:
    QemuFileStream();
    DISALLOW_COPY_AND_ASSIGN(QemuFileStream);

    QEMUFile* mFile;
};

}  // namespace qemu
}  // namespace android