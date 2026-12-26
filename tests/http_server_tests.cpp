#include <gtest/gtest.h>
#include <locale>
#include <sstream>
#include <utility>
#include "http.h"
#include "server.h"

namespace {
class RemappedNewline : public std::ctype<char> {
protected:
    char do_widen(char c) const override {
        return c == '\n' ? '|' : c;
    }

    const char* do_widen(const char* first, const char* last, char* out) const override {
        for (; first != last; ++first, ++out) {
            *out = do_widen(*first);
        }
        return last;
    }
};

template <typename Facet>
class HttpLocaleTest : public testing::Test {
protected:
    HttpLocaleTest()
        : previousLocale(std::locale::global(std::locale(std::locale::classic(),
                                                        new Facet))) {}

    ~HttpLocaleTest() override {
        std::locale::global(previousLocale);
    }

private:
    const std::locale previousLocale;
};

class GroupedDigits : public std::numpunct<char> {
protected:
    char do_thousands_sep() const override { return ','; }
    std::string do_grouping() const override { return "\1"; }
};

using HttpRequestLocaleTest = HttpLocaleTest<RemappedNewline>;
using HttpResponseLocaleTest = HttpLocaleTest<GroupedDigits>;
}

TEST_F(HttpResponseLocaleTest, WritesUngroupedStatusAndLength) {
    std::ostringstream probe;
    probe << 200;
    ASSERT_EQ(probe.str(), "2,0,0");

    std::string body(1234, 'x');
    body[42] = '\0';
    EXPECT_EQ(HTTP::GenerateResponse(HTTP::ParseHttpRequest(
                  "POST / HTTP/1.1\r\nContent-Length: 1234\r\n\r\n" + body)),
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 1234\r\n\r\n" + body);
    EXPECT_EQ(HTTP::GenerateResponse(HTTP::ParseHttpRequest("GET /binary.txt HTTP/1.1\r\n\r\n")),
              "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: 3\r\n\r\n" +
                  std::string("a\0b", 3));
    for (const std::string method : {"PUT", "DELETE"}) {
        EXPECT_EQ(HTTP::GenerateResponse(HTTP::ParseHttpRequest(method + " / HTTP/1.1\r\n\r\n")),
                  "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 36\r\n\r\n"
                  "<H1>Data Processed Successfully</H1>") << method;
    }
    EXPECT_EQ(HTTP::GenerateResponse(HTTP::ParseHttpRequest("GET /\r\n\r\n")),
              "HTTP/1.1 400 Bad Request\r\nContent-Type: text/html\r\nContent-Length: 15\r\n\r\n"
              "400 Bad Request");
    EXPECT_EQ(std::locale(), probe.getloc());
}

TEST_F(HttpRequestLocaleTest, UsesLiteralLineDelimiters) {
    const auto request = HTTP::ParseHttpRequest(
        "POST /example HTTP/1.1\r\n"
        "X-Example: a|b\r\n"
        "\r\n"
        "left|right");

    EXPECT_EQ(request.method, "POST");
    EXPECT_EQ(request.uri, "/example");
    EXPECT_EQ(request.protocol, "HTTP/1.1");
    ASSERT_EQ(request.headers.count("X-Example"), 1u);
    EXPECT_EQ(request.headers.at("X-Example"), "a|b");
    EXPECT_EQ(request.body, "left|right");
}

// Test case for parsing an HTTP request
TEST(HTTPServerTests, ParseHttpRequest) {
    std::string raw_request =
        "GET /index.html HTTP/1.1\r\n"
        "Host: www.example.com\r\n"
        "User-Agent: TestAgent/1.0\r\n"
        "Accept: text/html\r\n"
        "\r\n";

    HTTP::HTTPREQUEST request = HTTP::ParseHttpRequest(raw_request);

    ASSERT_EQ(request.method, "GET");
    ASSERT_EQ(request.uri, "/index.html");
    ASSERT_EQ(request.protocol, "HTTP/1.1");
    ASSERT_EQ(request.headers["Host"], "www.example.com");
    ASSERT_EQ(request.headers["User-Agent"], "TestAgent/1.0");
    ASSERT_EQ(request.headers["Accept"], "text/html");
}

// Test case for generating an HTTP response
TEST(HTTPServerTests, PreservesLegacyMultilineBodyOutput) {
    std::string input = "POST /example HTTP/1.1\r\n"
                        "X-Example: first\n"
                        "X-Example: final\r\n"
                        "\r\n"
                        "first\r\n\r\n";
    input.append("last\0byte", 9);

    const auto request = HTTP::ParseHttpRequest(input);

    EXPECT_EQ(request.protocol, "HTTP/1.1");
    EXPECT_EQ(request.headers.at("X-Example"), "final");
    EXPECT_EQ(request.body, std::string("first\rlast\0byte", 15));
}

TEST(HTTPServerTests, PostEchoPreservesLargeParsedBodyAndCallerOwnership) {
    std::string body(128 * 1024, 'x');
    body[body.size() / 2] = '\0';
    body.back() = 'z';
    const std::string length = "Content-Length: " + std::to_string(body.size()) + "\r\n";
    auto request = HTTP::ParseHttpRequest(
        "POST /example HTTP/1.1\r\n" + length + "\r\n" + body);
    ASSERT_EQ(request.body, body);

    const std::string expected =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\n" + length + "\r\n" + body;
    EXPECT_EQ(HTTP::GenerateResponse(request), expected);
    EXPECT_EQ(request.body, body);
    EXPECT_EQ(HTTP::GenerateResponse(std::move(request)), expected);
}

TEST(HTTPServerTests, LargeMultilinePostEchoUsesFoldedLength) {
    const std::string line(1024, 'x');
    std::string body;
    std::string folded;
    for (int i = 0; i < 128; ++i) {
        body += line + "\r\n\r\n\n";
        folded += line + "\r";
    }
    body.append("a\0z", 3);
    folded.append("a\0z", 3);

    auto request = HTTP::ParseHttpRequest(
        "POST /example HTTP/1.1\r\nContent-Length: " + std::to_string(body.size()) +
        "\r\n\r\n" + body);
    ASSERT_EQ(request.body, folded);
    EXPECT_EQ(HTTP::GenerateResponse(std::move(request)),
              "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: " +
              std::to_string(folded.size()) + "\r\n\r\n" + folded);
}

TEST(HTTPServerTests, GenerateResponse) {
    HTTP::HTTPREQUEST request;
    request.method = "GET";
    request.uri = "/index.html";
    request.protocol = "HTTP/1.1";
    request.headers["Host"] = "www.example.com";
    request.headers["User-Agent"] = "TestAgent/1.0";
    request.headers["Accept"] = "text/html";

    std::string response = HTTP::GenerateResponse(request);
    std::string expected_response =
        "HTTP/1.1 200 OK\r\n"
        "Content-Type: text/html\r\n"
        "Content-Length: 95\r\n"
        "\r\n"
        "<!DOCTYPE html><html><head><title>Test</title></head><body><h1>Hello, world!</h1></body></html>";

    ASSERT_EQ(response, expected_response);
}

// Test case for directory traversal attempt
TEST(HTTPServerTests, DirectoryTraversal) {
    HTTP::HTTPREQUEST request;
    request.method = "GET";
    request.uri = "/../etc/passwd";
    request.protocol = "HTTP/1.1";
    request.headers["Host"] = "www.example.com";
    request.headers["User-Agent"] = "TestAgent/1.0";
    request.headers["Accept"] = "text/html";

    std::string response = HTTP::GenerateResponse(request);

    // Check that it starts with the expected error status
    ASSERT_TRUE(response.find("HTTP/1.1 400 Bad Request") != std::string::npos);
}

TEST(HTTPServerTests, MalformedRequestLineReturnsBadRequest) {
    for (const std::string& raw : {
             "GET /index.html\r\n\r\n",
             "GET  HTTP/1.1\r\n\r\n",
             "GET /index.html HTTP/1.1 extra\r\n\r\n",
             "\r\n\r\n"}) {
        const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(raw));
        EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u) << raw;
    }
}

TEST(HTTPServerTests, RequestLineRequiresLineFeed) {
    const std::string line = "GET /index.html HTTP/1.1";
    for (const auto& truncated : {line, line + "\r"}) {
        const auto request = HTTP::ParseHttpRequest(truncated);
        EXPECT_TRUE(request.protocol.empty());
        const auto response = HTTP::GenerateResponse(request);
        EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u);
    }

    for (const std::string& ending : {"\n", "\r\n"}) {
        const auto request = HTTP::ParseHttpRequest(line + ending + "Host: example.test\r\n\r\nhello");
        EXPECT_EQ(request.protocol, "HTTP/1.1");
        EXPECT_EQ(request.headers.at("Host"), "example.test");
        EXPECT_EQ(request.body, "hello");
        EXPECT_EQ(HTTP::GenerateResponse(request).find("HTTP/1.1 200 OK\r\n"), 0u);
    }
}

TEST(HTTPServerTests, UnsupportedMethodStillReturnsMethodNotAllowed) {
    const auto response = HTTP::GenerateResponse(
        HTTP::ParseHttpRequest("PATCH /index.html HTTP/1.1\r\n\r\n"));
    EXPECT_EQ(response.find("HTTP/1.1 405 Method Not Allowed\r\n"), 0u);
}

TEST(HTTPServerTests, RequestMethodUsesTokenCharacters) {
    for (const std::string& method : {"GE/T", "GE(T", "GE:T", "G\xc3\x89T"}) {
        const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(
            method + " /index.html HTTP/1.1\r\n\r\n"));
        EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u) << method;
    }

    const auto request = HTTP::ParseHttpRequest("M-SEARCH /index.html HTTP/1.1\r\n\r\n");
    EXPECT_EQ(request.method, "M-SEARCH");
    const auto response = HTTP::GenerateResponse(request);
    EXPECT_EQ(response.find("HTTP/1.1 405 Method Not Allowed\r\n"), 0u);
}

TEST(HTTPServerTests, RequestVersionUsesHttpVersionSyntax) {
    for (const std::string& version : {"http/1.1", "HTTP/1", "HTTP/1-1",
                                      "HTTP/1.x", "HTTP/10.1", "HTTP/1.10"}) {
        const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(
            "GET /index.html " + version + "\r\n\r\n"));
        EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u) << version;
    }

    for (const std::string& version : {"HTTP/1.0", "HTTP/1.1"}) {
        const auto request = HTTP::ParseHttpRequest(
            "GET /index.html " + version + "\r\n\r\n");
        EXPECT_EQ(request.protocol, version);
        EXPECT_EQ(HTTP::GenerateResponse(request).find(version + " 200 OK\r\n"), 0u);
    }
}

TEST(HTTPServerTests, RequestLineTokensRejectControlBytes) {
    for (const std::string& line : {
             std::string("GE\0T", 4) + " /index.html HTTP/1.1",
             std::string("GET /in\x01" "dex.html HTTP/1.1"),
             std::string("GET /index.html HTTP/1.1\x7f")}) {
        const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(line + "\r\n\r\n"));
        EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u);
    }

    const auto request = HTTP::ParseHttpRequest("GET\t/index.html HTTP/1.1\r\n\r\n");
    EXPECT_EQ(request.method, "GET");
    EXPECT_EQ(request.uri, "/index.html");
    EXPECT_EQ(request.protocol, "HTTP/1.1");
}

TEST(HTTPServerTests, RequestLineRejectsLeadingAndTrailingWhitespace) {
    const std::string line = "GET /index.html HTTP/1.1";
    for (const char whitespace : {' ', '\t'}) {
        SCOPED_TRACE(static_cast<int>(whitespace));
        for (const auto& paddedLine : {whitespace + line, line + whitespace}) {
            const auto response = HTTP::GenerateResponse(
                HTTP::ParseHttpRequest(paddedLine + "\r\n\r\n"));
            EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u);
        }
    }

    const auto request = HTTP::ParseHttpRequest("GET \t/index.html\tHTTP/1.1\r\n\r\n");
    EXPECT_EQ(request.method, "GET");
    EXPECT_EQ(request.uri, "/index.html");
    EXPECT_EQ(request.protocol, "HTTP/1.1");
}

TEST(HTTPServerTests, RequestLineRejectsOtherWhitespaceControls) {
    for (const char control : {'\r', '\v', '\f'}) {
        SCOPED_TRACE(static_cast<int>(control));
        const std::string prefix = "GET /index.html HTTP/1.1";
        const auto betweenTokens = HTTP::ParseHttpRequest(
            std::string("GET") + control + " /index.html HTTP/1.1\r\n\r\n");
        const auto afterVersion = HTTP::ParseHttpRequest(prefix + control + "\r\n\r\n");
        EXPECT_EQ(HTTP::GenerateResponse(betweenTokens).find("HTTP/1.1 400 Bad Request\r\n"), 0u);
        EXPECT_EQ(HTTP::GenerateResponse(afterVersion).find("HTTP/1.1 400 Bad Request\r\n"), 0u);
    }
}

TEST(HTTPServerTests, WhitespaceOnlyHeaderReturnsBadRequest) {
    const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(
        "GET /index.html HTTP/1.1\r\n \r\n\r\n"));
    EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u);
}

TEST(HTTPServerTests, HeaderSectionRequiresCompleteSeparator) {
    const std::string requestLine = "GET /index.html HTTP/1.1\r\n";
    for (const std::string& suffix : {"", "Host: example.com", "Host: example.com\r\n",
                                          "\r", "Host: example.com\r\n\r"}) {
        const auto request = HTTP::ParseHttpRequest(requestLine + suffix);
        EXPECT_TRUE(request.protocol.empty()) << suffix.size();
        EXPECT_EQ(HTTP::GenerateResponse(request).find("HTTP/1.1 400 Bad Request\r\n"), 0u)
            << suffix.size();
    }

    for (const std::string& suffix : {"\r\n", "Host: example.com\r\n\r\n"}) {
        const auto request = HTTP::ParseHttpRequest(requestLine + suffix);
        EXPECT_EQ(request.protocol, "HTTP/1.1");
        EXPECT_EQ(HTTP::GenerateResponse(request).find("HTTP/1.1 200 OK\r\n"), 0u);
    }
}

TEST(HTTPServerTests, HeaderWithoutColonReturnsBadRequest) {
    const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(
        "GET /index.html HTTP/1.1\r\nHost example.com\r\n\r\n"));
    EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u);
}

TEST(HTTPServerTests, HeaderValueNeedsNoLeadingSpace) {
    const auto request = HTTP::ParseHttpRequest(
        "GET /index.html HTTP/1.1\r\nHost:example.com\r\nReferer:https://example.com/a\r\n\r\n");
    EXPECT_EQ(request.protocol, "HTTP/1.1");
    EXPECT_EQ(request.headers.at("Host"), "example.com");
    EXPECT_EQ(request.headers.at("Referer"), "https://example.com/a");
}

TEST(HTTPServerTests, HeaderTabWhitespace) {
    const auto request = HTTP::ParseHttpRequest(
        "GET /index.html HTTP/1.1\r\nHost:\t example.com \t\r\n\r\n");
    EXPECT_EQ(request.protocol, "HTTP/1.1");
    EXPECT_EQ(request.headers.at("Host"), "example.com");

    const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(
        "GET /index.html HTTP/1.1\r\nHost\t: example.com\r\n\r\n"));
    EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u);
}

TEST(HTTPServerTests, HeaderTrimmingPreservesValueContents) {
    const auto request = HTTP::ParseHttpRequest(
        "GET /index.html HTTP/1.1\r\n"
        "X-Empty:\r\n"
        "X-Padding: \t \r\n"
        "X-Value: \tleft:\t right \t\r\n"
        "\r\n");

    ASSERT_EQ(request.protocol, "HTTP/1.1");
    EXPECT_EQ(request.headers.at("X-Empty"), "");
    EXPECT_EQ(request.headers.at("X-Padding"), "");
    EXPECT_EQ(request.headers.at("X-Value"), "left:\t right");
}

TEST(HTTPServerTests, HeaderNameRejectsEmbeddedWhitespace) {
    for (const std::string& name : {"Bad Name", "Bad\tName", "Bad\rName"}) {
        const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(
            "GET /index.html HTTP/1.1\r\n" + name + ": value\r\n\r\n"));
        EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u) << name;
    }
}

TEST(HTTPServerTests, HeaderNameRejectsControlBytes) {
    for (const char control : {'\0', '\x01', '\x1f', '\x7f'}) {
        const std::string name = std::string("Bad") + control + "Name";
        const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(
            "GET /index.html HTTP/1.1\r\n" + name + ": value\r\n\r\n"));
        EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u)
            << static_cast<int>(control);
    }
}

TEST(HTTPServerTests, HeaderNameUsesTokenCharacters) {
    const auto request = HTTP::ParseHttpRequest(
        "GET /index.html HTTP/1.1\r\nX_Trace-Id!:#ok\r\n\r\n");
    EXPECT_EQ(request.headers.at("X_Trace-Id!"), "#ok");

    for (const std::string& name : {"Bad/Name", "Bad(Name", "Bad=Name", "Bad,Name"}) {
        const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(
            "GET /index.html HTTP/1.1\r\n" + name + ": value\r\n\r\n"));
        EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u) << name;
    }
}

TEST(HTTPServerTests, HeaderValueRejectsControlBytes) {
    for (const char control : {'\0', '\x01', '\x1f', '\x7f', '\r'}) {
        const std::string value = std::string("before") + control + "after";
        const auto response = HTTP::GenerateResponse(HTTP::ParseHttpRequest(
            "GET /index.html HTTP/1.1\r\nX-Value: " + value + "\r\n\r\n"));
        EXPECT_EQ(response.find("HTTP/1.1 400 Bad Request\r\n"), 0u)
            << static_cast<int>(control);
    }
}

TEST(HTTPServerTests, EmptyFileReturnsZeroLength) {
    EXPECT_EQ(HTTP::GenerateResponse(HTTP::ParseHttpRequest("GET /empty.txt HTTP/1.1\r\n\r\n")),
              "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
              "Content-Length: 0\r\n\r\n");
}

TEST(HTTPServerTests, MissingFileAndDirectoryReturnNotFound) {
    for (const std::string path : {"/missing.txt", "/."}) {
        SCOPED_TRACE(path);
        EXPECT_EQ(HTTP::GenerateResponse(HTTP::ParseHttpRequest("GET " + path + " HTTP/1.1\r\n\r\n")),
                  "HTTP/1.1 404 Not Found\r\nContent-Type: text/html\r\n"
                  "Content-Length: 13\r\n\r\n404 Not Found");
    }
}

TEST(HTTPServerTests, BinaryResponsePreservesLength) {
    HTTP::HTTPREQUEST request;
    request.method = "GET";
    request.uri = "/binary.txt";
    request.protocol = "HTTP/1.1";
    std::string response = HTTP::GenerateResponse(request);
    const auto split = response.find("\r\n\r\n");
    ASSERT_NE(split, std::string::npos);
    EXPECT_NE(response.find("Content-Length: 3\r\n"), std::string::npos);
    EXPECT_EQ(response.substr(split + 4), std::string("a\0b", 3));
}
