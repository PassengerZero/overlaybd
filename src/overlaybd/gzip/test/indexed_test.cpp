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

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <zlib.h>

#include <photon/common/alog.h>
#include <photon/fs/localfs.h>
#include <photon/photon.h>

#include "../../gzindex/gzfile.h"
#include "../../gzindex/gzfile_index.h"
#include "../gz.h"

namespace {

bool write_gzip_file(const std::string &path, const std::string &payload) {
    auto *writer = gzopen(path.c_str(), "wb");
    if (writer == nullptr)
        return false;
    if (!payload.empty()) {
        int written = gzwrite(writer, payload.data(), static_cast<unsigned int>(payload.size()));
        if (written != static_cast<int>(payload.size())) {
            gzclose(writer);
            return false;
        }
    }
    return gzclose(writer) == Z_OK;
}

bool read_all_bytes(const std::string &path, std::string &out) {
    auto *fs = photon::fs::new_localfs_adaptor();
    if (fs == nullptr)
        return false;
    DEFER(delete fs);
    auto *f = fs->open(path.c_str(), O_RDONLY, 0644);
    if (f == nullptr)
        return false;
    DEFER(delete f);
    struct stat st{};
    if (f->fstat(&st) != 0)
        return false;
    out.resize(static_cast<size_t>(st.st_size));
    if (st.st_size == 0)
        return true;
    return f->pread(&out[0], out.size(), 0) == static_cast<ssize_t>(out.size());
}

bool write_all_bytes(const std::string &path, const std::string &data) {
    auto *fs = photon::fs::new_localfs_adaptor();
    if (fs == nullptr)
        return false;
    DEFER(delete fs);
    auto *f = fs->open(path.c_str(), O_CREAT | O_TRUNC | O_WRONLY, 0644);
    if (f == nullptr)
        return false;
    DEFER(delete f);
    if (data.empty())
        return true;
    return f->pwrite(data.data(), data.size(), 0) == static_cast<ssize_t>(data.size());
}

class IndexedGzTest : public ::testing::Test {
protected:
    void SetUp() override {
        char tmpl[] = "/tmp/overlaybd-indexed-gzip-XXXXXX";
        ASSERT_NE(mkdtemp(tmpl), nullptr);
        dir_ = tmpl;
        fs_ = photon::fs::new_localfs_adaptor();
        ASSERT_NE(fs_, nullptr);

        payload_.reserve(3 << 20);
        for (size_t i = 0; i < (3 << 20); ++i)
            payload_.push_back(static_cast<char>('a' + ((i * 7 + (i >> 10)) % 26)));

        gzip_path_ = dir_ + "/layer.tar.gz";
        ref_index_path_ = dir_ + "/ref.gzip.meta";
        index_path_ = dir_ + "/single.gzip.meta";
        ASSERT_TRUE(write_gzip_file(gzip_path_, payload_));

        auto *ref_src = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
        ASSERT_NE(ref_src, nullptr);
        DEFER(delete ref_src);
        ASSERT_EQ(create_gz_index(ref_src, ref_index_path_.c_str(), 1 << 20), 0);
        ASSERT_TRUE(read_all_bytes(ref_index_path_, ref_index_bytes_));
    }

    void TearDown() override {
        delete fs_;
        fs_ = nullptr;
        for (const auto &p : extra_files_)
            (void)::unlink(p.c_str());
        (void)::unlink(gzip_path_.c_str());
        (void)::unlink(ref_index_path_.c_str());
        (void)::unlink(index_path_.c_str());
        (void)::rmdir(dir_.c_str());
    }

    std::string temp_file(const std::string &name) {
        std::string p = dir_ + "/" + name;
        extra_files_.push_back(p);
        return p;
    }

    std::string dir_;
    std::string gzip_path_;
    std::string ref_index_path_;
    std::string index_path_;
    std::string payload_;
    std::string ref_index_bytes_;
    std::vector<std::string> extra_files_;
    photon::fs::IFileSystem *fs_ = nullptr;
};

TEST_F(IndexedGzTest, MatchesCreateGzIndexByteForByteAndPread) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        std::string actual;
        actual.reserve(payload_.size());
        std::vector<char> buf(8192);
        for (;;) {
            auto n = indexed->read(buf.data(), buf.size());
            ASSERT_GE(n, 0);
            if (n == 0)
                break;
            actual.append(buf.data(), static_cast<size_t>(n));
        }
        EXPECT_EQ(actual, payload_);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        ASSERT_EQ(finalizer->finalize_index(), 0);
        // Finalization must be idempotent.
        ASSERT_EQ(finalizer->finalize_index(), 0);
    }

    std::string actual_index;
    ASSERT_TRUE(read_all_bytes(index_path_, actual_index));
    EXPECT_EQ(actual_index, ref_index_bytes_);

    // Verify random pread via runtime GzFile using the produced index.
    auto *gz_data = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    auto *gz_idx = fs_->open(index_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(gz_data, nullptr);
    ASSERT_NE(gz_idx, nullptr);
    auto *gz = new_gzfile(gz_data, gz_idx, true);
    ASSERT_NE(gz, nullptr);
    DEFER(delete gz);

    const off_t offsets[] = {0, 512, (1 << 20) + 123, (2 << 20) + 4096,
                             static_cast<off_t>(payload_.size() - 4096)};
    for (off_t off : offsets) {
        std::string buf(4096, '\0');
        ASSERT_EQ(gz->pread(&buf[0], buf.size(), off), static_cast<ssize_t>(buf.size()));
        EXPECT_EQ(buf, payload_.substr(static_cast<size_t>(off), buf.size()));
    }
}

TEST_F(IndexedGzTest, ForwardSeekMatchesCreateGzIndexByteForByte) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        std::string head(512, '\0');
        ASSERT_EQ(indexed->read(&head[0], head.size()), 512);
        EXPECT_EQ(head, payload_.substr(0, 512));
        EXPECT_EQ(indexed->lseek(0, SEEK_CUR), 512);

        // Skip across multiple checkpoints via SEEK_CUR (UnTar meta_only pattern).
        const off_t skip1 = (1 << 20) + 1536;
        EXPECT_EQ(indexed->lseek(skip1, SEEK_CUR), 512 + skip1);

        std::string mid(1024, '\0');
        ASSERT_EQ(indexed->read(&mid[0], mid.size()), 1024);
        EXPECT_EQ(mid, payload_.substr(static_cast<size_t>(512 + skip1), 1024));

        // Forward SEEK_SET to an offset beyond the second checkpoint.
        const off_t target = (2 << 20) + 8192;
        EXPECT_EQ(indexed->lseek(target, SEEK_SET), target);

        std::string tail(2048, '\0');
        ASSERT_EQ(indexed->read(&tail[0], tail.size()), 2048);
        EXPECT_EQ(tail, payload_.substr(static_cast<size_t>(target), 2048));

        // Stop early before EOF (like UnTar stopping at zero tar blocks) and finalize.
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        ASSERT_EQ(finalizer->finalize_index(), 0);
    }

    std::string actual_index;
    ASSERT_TRUE(read_all_bytes(index_path_, actual_index));
    EXPECT_EQ(actual_index, ref_index_bytes_);
}

TEST_F(IndexedGzTest, RejectsInvalidSpanAndSeek) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    errno = 0;
    EXPECT_EQ(open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1024), nullptr);
    EXPECT_EQ(errno, EINVAL);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    DEFER(delete indexed);

    char buf[256];
    ASSERT_EQ(indexed->read(buf, sizeof(buf)), static_cast<ssize_t>(sizeof(buf)));

    errno = 0;
    EXPECT_EQ(indexed->lseek(-1, SEEK_CUR), -1);
    EXPECT_EQ(errno, ESPIPE);

    errno = 0;
    EXPECT_EQ(indexed->lseek(0, SEEK_SET), -1);
    EXPECT_EQ(errno, ESPIPE);

    errno = 0;
    EXPECT_EQ(indexed->lseek(0, SEEK_END), -1);
    EXPECT_EQ(errno, ESPIPE);
}

TEST_F(IndexedGzTest, UnfinalizedDestructorUnlinksPartialIndex) {
    auto *source = fs_->open(gzip_path_.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    char buf[4096];
    ASSERT_EQ(indexed->read(buf, sizeof(buf)), static_cast<ssize_t>(sizeof(buf)));
    delete indexed;

    EXPECT_NE(::access(index_path_.c_str(), F_OK), 0);
}

TEST_F(IndexedGzTest, RejectsTruncatedGzipAndCleansUpIndex) {
    std::string raw;
    ASSERT_TRUE(read_all_bytes(gzip_path_, raw));
    ASSERT_GT(raw.size(), 32U);
    raw.resize(raw.size() - 16);

    const std::string truncated = temp_file("truncated.gz");
    ASSERT_TRUE(write_all_bytes(truncated, raw));

    auto *source = fs_->open(truncated.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        std::vector<char> buf(16384);
        ssize_t n = 0;
        do {
            n = indexed->read(buf.data(), buf.size());
        } while (n > 0);
        EXPECT_EQ(n, -1);
        // Once in error state, subsequent reads and finalization must fail immediately.
        EXPECT_EQ(indexed->read(buf.data(), buf.size()), -1);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        EXPECT_EQ(finalizer->finalize_index(), -1);
    }
    EXPECT_NE(::access(index_path_.c_str(), F_OK), 0);
}

TEST_F(IndexedGzTest, RejectsCorruptedCrcAndCleansUpIndex) {
    std::string raw;
    ASSERT_TRUE(read_all_bytes(gzip_path_, raw));
    ASSERT_GT(raw.size(), 16U);
    raw[raw.size() - 6] ^= 0x5a;

    const std::string bad_crc = temp_file("bad_crc.gz");
    ASSERT_TRUE(write_all_bytes(bad_crc, raw));

    auto *source = fs_->open(bad_crc.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        EXPECT_EQ(finalizer->finalize_index(), -1);
    }
    EXPECT_NE(::access(index_path_.c_str(), F_OK), 0);
}

TEST_F(IndexedGzTest, RejectsMultiMemberGzip) {
    const std::string part1 = temp_file("part1.gz");
    const std::string part2 = temp_file("part2.gz");
    const std::string multi = temp_file("multi.gz");
    ASSERT_TRUE(write_gzip_file(part1, std::string(4096, 'x')));
    ASSERT_TRUE(write_gzip_file(part2, std::string(4096, 'y')));

    std::string b1, b2;
    ASSERT_TRUE(read_all_bytes(part1, b1));
    ASSERT_TRUE(read_all_bytes(part2, b2));
    ASSERT_TRUE(write_all_bytes(multi, b1 + b2));

    auto *source = fs_->open(multi.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        std::vector<char> buf(8192);
        errno = 0;
        EXPECT_EQ(indexed->read(buf.data(), buf.size()), -1);
        EXPECT_EQ(errno, EINVAL);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        EXPECT_EQ(finalizer->finalize_index(), -1);
    }
    EXPECT_NE(::access(index_path_.c_str(), F_OK), 0);
}

TEST_F(IndexedGzTest, EmptyGzipMatchesCreateGzIndex) {
    const std::string empty_gz = temp_file("empty.gz");
    const std::string empty_ref = temp_file("empty.ref.meta");
    ASSERT_TRUE(write_gzip_file(empty_gz, ""));

    {
        auto *ref_src = fs_->open(empty_gz.c_str(), O_RDONLY, 0644);
        ASSERT_NE(ref_src, nullptr);
        DEFER(delete ref_src);
        ASSERT_EQ(create_gz_index(ref_src, empty_ref.c_str(), 1 << 20), 0);
    }

    auto *source = fs_->open(empty_gz.c_str(), O_RDONLY, 0644);
    ASSERT_NE(source, nullptr);
    DEFER(delete source);

    auto *indexed = open_indexed_gzfile_adaptor(source, index_path_.c_str(), 1 << 20);
    ASSERT_NE(indexed, nullptr);
    {
        DEFER(delete indexed);
        char buf[64];
        EXPECT_EQ(indexed->read(buf, sizeof(buf)), 0);
        auto *finalizer = dynamic_cast<IIndexedGzFile *>(indexed);
        ASSERT_NE(finalizer, nullptr);
        ASSERT_EQ(finalizer->finalize_index(), 0);
    }

    std::string ref_bytes, actual_bytes;
    ASSERT_TRUE(read_all_bytes(empty_ref, ref_bytes));
    ASSERT_TRUE(read_all_bytes(index_path_, actual_bytes));
    EXPECT_EQ(actual_bytes, ref_bytes);
}

} // namespace

int main(int argc, char **argv) {
    set_log_output_level(1);
    ::testing::InitGoogleTest(&argc, argv);
    if (photon::init(photon::INIT_EVENT_DEFAULT, photon::INIT_IO_DEFAULT) != 0)
        return 1;
    int ret = RUN_ALL_TESTS();
    photon::fini();
    return ret;
}
