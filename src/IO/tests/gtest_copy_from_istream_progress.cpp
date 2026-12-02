#include <gtest/gtest.h>

#include <IO/SeekableReadBuffer.h>

#include <algorithm>
#include <cstring>
#include <istream>
#include <sstream>
#include <streambuf>
#include <string>
#include <vector>

using namespace DB;

namespace
{

/// A stream that has the first byte ready and then hands out the rest in separate pieces, recording
/// how many bytes the consumer has been told about at the moment each piece is requested.
/// It stands for a connection that delivers the first byte and then stalls.
class PiecewiseStreamBuf : public std::streambuf
{
public:
    PiecewiseStreamBuf(std::string data_, size_t piece_size_, const size_t & reported_)
        : data(std::move(data_)), piece_size(piece_size_), reported(reported_)
    {
    }

    /// For every piece, the number of bytes reported through the callback before the piece was read.
    std::vector<size_t> reported_before_piece;

protected:
    int_type underflow() override
    {
        if (offset >= data.size())
            return traits_type::eof();
        reported_before_piece.push_back(reported);
        size_t size = std::min(piece_size, data.size() - offset);
        piece.assign(data, offset, size);
        offset += size;
        setg(piece.data(), piece.data(), piece.data() + size);
        return traits_type::to_int_type(*gptr());
    }

private:
    std::string data;
    size_t piece_size;
    const size_t & reported;
    size_t offset = 0;
    std::string piece;
};

}

/// The first byte must be reported as soon as it arrives, before the rest of the data is waited for.
/// Otherwise, for a read of up to one chunk the callback is called when the read is already over,
/// and a consumer cannot tell time-to-first-byte from the total read time.
TEST(CopyFromIStreamWithProgressCallback, FirstByteIsReportedBeforeTheRest)
{
    const std::string data(1000, 'x');
    size_t reported = 0;
    PiecewiseStreamBuf streambuf(data, /*piece_size_=*/ 100, reported);
    std::istream istr(&streambuf);

    std::vector<size_t> calls;
    std::vector<char> to(data.size());
    size_t bytes_copied = 0;
    bool cancelled = true;
    copyFromIStreamWithProgressCallback(
        istr, to.data(), to.size(),
        [&](size_t m) { calls.push_back(m); reported = m; return false; },
        &bytes_copied, &cancelled);

    EXPECT_EQ(bytes_copied, data.size());
    EXPECT_FALSE(cancelled);
    EXPECT_EQ(std::string(to.begin(), to.end()), data);

    ASSERT_FALSE(calls.empty());
    EXPECT_EQ(calls.front(), 1u);
    EXPECT_EQ(calls.back(), data.size());
    EXPECT_TRUE(std::is_sorted(calls.begin(), calls.end()));
    EXPECT_EQ(std::adjacent_find(calls.begin(), calls.end()), calls.end());

    /// The second piece was requested only after the first byte had been reported.
    ASSERT_GE(streambuf.reported_before_piece.size(), 2u);
    EXPECT_EQ(streambuf.reported_before_piece[0], 0u);
    EXPECT_EQ(streambuf.reported_before_piece[1], 1u);
}

TEST(CopyFromIStreamWithProgressCallback, CancelAfterFirstByte)
{
    const std::string data(1000, 'x');
    size_t reported = 0;
    PiecewiseStreamBuf streambuf(data, 100, reported);
    std::istream istr(&streambuf);

    std::vector<char> to(data.size());
    size_t bytes_copied = 0;
    bool cancelled = false;
    copyFromIStreamWithProgressCallback(
        istr, to.data(), to.size(), [&](size_t) { return true; }, &bytes_copied, &cancelled);

    EXPECT_EQ(bytes_copied, 1u);
    EXPECT_TRUE(cancelled);
}

TEST(CopyFromIStreamWithProgressCallback, NoCallbackAndSingleByte)
{
    const std::string data = "abc";
    {
        std::istringstream istr(data);
        std::vector<char> to(data.size());
        size_t bytes_copied = 0;
        copyFromIStreamWithProgressCallback(istr, to.data(), to.size(), {}, &bytes_copied);
        EXPECT_EQ(bytes_copied, 3u);
        EXPECT_EQ(std::string(to.begin(), to.end()), data);
    }
    {
        /// A one-byte read has no "rest": the callback is called once.
        std::istringstream istr(data);
        char to = 0;
        std::vector<size_t> calls;
        size_t bytes_copied = 0;
        copyFromIStreamWithProgressCallback(istr, &to, 1, [&](size_t m) { calls.push_back(m); return false; }, &bytes_copied);
        EXPECT_EQ(bytes_copied, 1u);
        EXPECT_EQ(calls, std::vector<size_t>{1});
    }
}

/// A cancel requested by the report of the last, short, read of the stream is not lost, even though that read
/// has reached the end of the stream.
TEST(CopyFromIStreamWithProgressCallback, CancelOnTheShortReadAtTheEndOfTheStream)
{
    const std::string data = "hello";
    std::istringstream istr(data);
    std::vector<char> to(100);
    std::vector<size_t> calls;
    size_t bytes_copied = 0;
    bool cancelled = false;
    copyFromIStreamWithProgressCallback(
        istr, to.data(), to.size(),
        [&](size_t m) { calls.push_back(m); return calls.size() == 2; },
        &bytes_copied, &cancelled);

    EXPECT_EQ(bytes_copied, data.size());
    EXPECT_TRUE(cancelled);
    EXPECT_EQ(calls, (std::vector<size_t>{1, 5}));
}
