/*
   Copyright The Overlaybd Authors

   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at

       http://www.apache.org/licenses/LICENSE-2.0

   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.
*/

#include "gz.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <zlib.h>

#include <photon/common/alog.h>
#include <photon/fs/filesystem.h>
#include <photon/fs/localfs.h>
#include <photon/fs/virtual-file.h>

#include "../gzindex/gzfile_index.h"

namespace {

using photon::fs::IFile;
using photon::fs::VirtualReadOnlyFile;

class IndexedGzFile final : public VirtualReadOnlyFile, public IIndexedGzFile {
public:
    IndexedGzFile(IFile *source, const char *index_path, off_t span)
        : source_(source), index_path_(index_path), span_(span) {
        struct stat st{};
        if (source_ == nullptr || source_->fstat(&st) != 0) {
            error_ = EIO;
            return;
        }
        compressed_size_ = st.st_size;
        index_file_ = photon::fs::open_localfile_adaptor(
            index_path_.c_str(), O_TRUNC | O_CREAT | O_RDWR, 0644);
        if (index_file_ == nullptr) {
            error_ = errno == 0 ? EIO : errno;
            return;
        }
        if (init_index_header(source_, index_header_, span_, GZ_DICT_COMPERSS_ALGO,
                              GZ_COMPRESS_LEVEL) != 0) {
            error_ = EIO;
            return;
        }
        index_filter_ = new_index_filter(&index_header_, &indexes_, index_file_);
        if (index_filter_ == nullptr) {
            error_ = ENOMEM;
            return;
        }
        std::memset(&stream_, 0, sizeof(stream_));
        if (inflateInit2(&stream_, 47) != Z_OK) {
            error_ = EIO;
            return;
        }
        inflate_initialized_ = true;
        ready_ = true;
    }

    ~IndexedGzFile() override {
        if (inflate_initialized_)
            (void)inflateEnd(&stream_);
        delete_index_filter(index_filter_);
        for (auto *entry : indexes_)
            delete entry;
        delete index_file_;
        if (!index_finalized_ && !index_path_.empty()) {
            auto *lfs = photon::fs::new_localfs_adaptor();
            if (lfs != nullptr) {
                (void)lfs->unlink(index_path_.c_str());
                delete lfs;
            }
        }
    }

    bool ready() const {
        return ready_;
    }

    int error() const {
        return error_;
    }

    photon::fs::IFileSystem *filesystem() override {
        return nullptr;
    }

    int fstat(struct stat *buf) override {
        if (buf == nullptr) {
            errno = EINVAL;
            return -1;
        }
        std::memset(buf, 0, sizeof(*buf));
        buf->st_size = compressed_size_;
        return 0;
    }

    off_t lseek(off_t offset, int whence) override {
        if (!ready_ || error_ != 0) {
            errno = error_ == 0 ? EIO : error_;
            return -1;
        }
        off_t skip = 0;
        if (whence == SEEK_CUR && offset >= 0) {
            skip = offset;
        } else if (whence == SEEK_SET && offset >= current_offset_) {
            skip = offset - current_offset_;
        } else {
            errno = ESPIPE;
            return -1;
        }

        while (skip > 0) {
            auto available = buffered_end_ - buffered_offset_;
            if (available != 0) {
                auto n = static_cast<size_t>(std::min<off_t>(skip, static_cast<off_t>(available)));
                buffered_offset_ += n;
                current_offset_ += static_cast<off_t>(n);
                skip -= static_cast<off_t>(n);
                continue;
            }
            if (stream_end_) {
                return fail(EIO);
            }
            if (step_inflate() != 0) {
                return -1;
            }
        }
        return current_offset_;
    }

    ssize_t read(void *buf, size_t count) override {
        if (!ready_ || error_ != 0) {
            errno = error_ == 0 ? EIO : error_;
            return -1;
        }
        if (buf == nullptr && count != 0) {
            errno = EINVAL;
            return -1;
        }

        auto *dst = static_cast<unsigned char *>(buf);
        size_t copied = 0;
        while (copied < count) {
            auto available = buffered_end_ - buffered_offset_;
            if (available != 0) {
                auto n = std::min(available, count - copied);
                std::memcpy(dst + copied, output_.data() + buffered_offset_, n);
                buffered_offset_ += n;
                copied += n;
                continue;
            }
            if (stream_end_)
                break;
            if (step_inflate() != 0)
                return -1;
        }
        current_offset_ += static_cast<off_t>(copied);
        return static_cast<ssize_t>(copied);
    }

    int finalize_index() override {
        if (index_finalized_)
            return 0;
        if (!ready_ || error_ != 0) {
            errno = error_ == 0 ? EIO : error_;
            return -1;
        }
        while (!stream_end_) {
            buffered_offset_ = buffered_end_;
            if (step_inflate() != 0)
                return -1;
        }
        if (save_index_to_file(index_header_, indexes_, index_file_, compressed_size_) != 0) {
            return fail(EIO);
        }
        index_finalized_ = true;
        return 0;
    }

private:
    int fail(int err) {
        error_ = err == 0 ? EIO : err;
        errno = error_;
        return -1;
    }

    int step_inflate() {
        if (stream_.avail_in == 0) {
            auto n = source_->read(input_.data(), input_.size());
            if (n < 0)
                return fail(errno);
            if (n == 0)
                return fail(EIO);
            stream_.next_in = input_.data();
            stream_.avail_in = static_cast<uInt>(n);
        }

        if (stream_.avail_out == 0) {
            stream_.next_out = output_.data();
            stream_.avail_out = static_cast<uInt>(output_.size());
        }
        auto output_offset = output_.size() - stream_.avail_out;
        auto input_before = stream_.avail_in;
        auto output_before = stream_.avail_out;
        auto ret = inflate(&stream_, Z_BLOCK);
        auto input_used = input_before - stream_.avail_in;
        auto output_produced = output_before - stream_.avail_out;
        compressed_offset_ += input_used;
        uncompressed_offset_ += output_produced;

        if (ret != Z_OK && ret != Z_STREAM_END && ret != Z_BUF_ERROR) {
            LOG_ERROR("indexed gzip inflate failed, ret `", ret);
            return fail(EIO);
        }

        if (ret == Z_STREAM_END) {
            if (stream_.avail_in > 0 || compressed_offset_ != compressed_size_) {
                LOG_ERROR("trailing data or multi-member gzip is unsupported (consumed ` of `)",
                          compressed_offset_, compressed_size_);
                return fail(EINVAL);
            }
            stream_end_ = true;
            index_header_.uncompress_file_size = uncompressed_offset_;
        } else if (create_index_entry(stream_, index_filter_, compressed_offset_,
                                      uncompressed_offset_, output_.data()) != 0) {
            return fail(EIO);
        } else if (ret == Z_BUF_ERROR && input_used == 0 && output_produced == 0) {
            return fail(EIO);
        }

        buffered_offset_ = output_offset;
        buffered_end_ = output_offset + output_produced;
        return 0;
    }

    IFile *source_ = nullptr; // owned by the caller
    IFile *index_file_ = nullptr;
    std::string index_path_;
    off_t span_ = GZ_CHUNK_SIZE;
    off_t compressed_size_ = 0;
    off_t compressed_offset_ = 0;
    off_t uncompressed_offset_ = 0;
    off_t current_offset_ = 0;
    bool ready_ = false;
    bool stream_end_ = false;
    bool inflate_initialized_ = false;
    bool index_finalized_ = false;
    int error_ = 0;

    z_stream stream_{};
    IndexFileHeader index_header_{};
    INDEX indexes_;
    IndexFilterRecorder *index_filter_ = nullptr;
    std::array<unsigned char, WINSIZE> input_{};
    std::array<unsigned char, WINSIZE> output_{};
    size_t buffered_offset_ = 0;
    size_t buffered_end_ = 0;
};

} // namespace

photon::fs::IFile *open_indexed_gzfile_adaptor(photon::fs::IFile *source,
                                               const char *index_path, off_t span) {
    if (source == nullptr || index_path == nullptr ||
        span < static_cast<off_t>(DEFLATE_BLOCK_UNCOMPRESS_MAX_SIZE)) {
        errno = EINVAL;
        return nullptr;
    }
    auto *file = new IndexedGzFile(source, index_path, span);
    if (!file->ready()) {
        errno = file->error() == 0 ? EIO : file->error();
        delete file;
        return nullptr;
    }
    return file;
}
