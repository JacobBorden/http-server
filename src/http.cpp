#include "http.h"
#include <algorithm>
#include <filesystem>
#include <locale>
#include <string_view>
#include <utility>

namespace {
std::ostringstream MakeResponseStream()
{
	// HTTP status codes and byte counts must never use locale-specific grouping.
	std::ostringstream stream;
	stream.imbue(std::locale::classic());
	return stream;
}

bool IsHttpVersion(std::string_view version)
{
	return version.size() == 8 && version.starts_with("HTTP/") &&
		version[5] >= '0' && version[5] <= '9' && version[6] == '.' &&
		version[7] >= '0' && version[7] <= '9';
}

bool IsHttpTokenCharacter(unsigned char c)
{
	constexpr std::string_view punctuation = "!#$%&'*+-.^_`|~";
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		(c >= '0' && c <= '9') ||
		punctuation.find(c) != std::string_view::npos;
}
std::string_view TrimWhitespace(std::string_view str)
{
	const char* whitespace = " \t\r";
	const auto start = str.find_first_not_of(whitespace);
	if (start == std::string_view::npos)
		return "";

	const auto end = str.find_last_not_of(whitespace);
	return str.substr(start, end - start + 1);
}
}

std::string trim(const std::string& str)
{
	return std::string(TrimWhitespace(str));
}

HTTP::HTTPREQUEST HTTP::ParseHttpRequest(std::string _pRequest)
{
	HTTPREQUEST request;
	const auto lineEnd = _pRequest.find('\n');
	if (lineEnd == std::string::npos)
		return request;

	std::string_view requestLine(_pRequest.data(), lineEnd);
	if (!requestLine.empty() && requestLine.back() == '\r')
		requestLine.remove_suffix(1);

	if (requestLine.empty() || requestLine.front() == ' ' || requestLine.front() == '\t' ||
		requestLine.back() == ' ' || requestLine.back() == '\t') {
		return request;
	}

	if (std::any_of(requestLine.begin(), requestLine.end(), [](unsigned char c) {
		return (c < 0x20 && c != '\t') || c == 0x7f;
	})) {
		return request;
	}

	const char* separators = " \t";
	std::size_t position = 0;
	const auto readField = [&](std::string& field) {
		const auto start = requestLine.find_first_not_of(separators, position);
		if (start == std::string::npos)
			return false;

		position = requestLine.find_first_of(separators, start);
		const auto end = position == std::string::npos ? requestLine.size() : position;
		field.assign(requestLine.substr(start, end - start));
		return true;
	};

	if (!readField(request.method) || !readField(request.uri) ||
		!readField(request.protocol) || position != std::string::npos) {
		request.protocol.clear();
		return request;
	}
	if (!std::all_of(request.method.begin(), request.method.end(), IsHttpTokenCharacter) ||
		!IsHttpVersion(request.protocol)) {
		request.protocol.clear();
		return request;
	}
	auto remaining = std::string_view(_pRequest).substr(lineEnd + 1);
	for (;;)
	{
		const auto headerEnd = remaining.find('\n');
		const auto line = remaining.substr(0, headerEnd);
		remaining.remove_prefix(line.size());
		if (!remaining.empty()) {
			remaining.remove_prefix(1);
			if (line == "\r")
				break;
		}

		const auto colon = line.find(':');
		if (colon == std::string_view::npos || colon == 0 ||
			!std::all_of(line.begin(), line.begin() + colon, IsHttpTokenCharacter)) {
			request.protocol.clear();
			return request;
		}
		const auto valueStart = colon + 1;
		const auto valueEnd = line.back() == '\r' ? line.end() - 1 : line.end();
		if (std::any_of(line.begin() + valueStart, valueEnd, [](unsigned char c) {
			return (c < 0x20 && c != '\t') || c == 0x7f;
		})) {
			request.protocol.clear();
			return request;
		}
		request.headers.insert_or_assign(std::string(line.substr(0, colon)), TrimWhitespace(line.substr(valueStart)));
	}

	// Folding can only shorten the received body, regardless of Content-Length.
	request.body.reserve(remaining.size());
	// Preserve the legacy body format by joining the lines and skipping bare CR lines.
	while (!remaining.empty())
	{
		const auto bodyEnd = remaining.find('\n');
		const auto line = remaining.substr(0, bodyEnd);
		if (line != "\r")
			request.body.append(line);
		if (bodyEnd == std::string_view::npos)
			break;
		remaining.remove_prefix(bodyEnd + 1);
	}
	return request;
}

std::string HTTP::GenerateResponse(HTTP::HTTPREQUEST _pRequest)
{
	if (_pRequest.method.empty() || _pRequest.uri.empty() || _pRequest.protocol.empty())
		return GenerateErrorResponse("400 Bad Request", 400);

	if (_pRequest.method == "GET")
		return HandleGetRequest(_pRequest);
	else if(_pRequest.method == "POST")
		return HandlePostRequest(std::move(_pRequest));
	else if(_pRequest.method == "PUT")
		return HandlePutRequest(_pRequest);
	else if( _pRequest.method == "DELETE")
		return HandleDeleteRequest(_pRequest);
	else
		return HandleInvalidMethod(_pRequest);

}

std::string HTTP::HandleInvalidMethod(HTTP::HTTPREQUEST _pRequest)
{
	return GenerateErrorResponse("405 Method Not Allowed", 405);
}

std::string HTTP::HandleGetRequest(HTTP::HTTPREQUEST _pRequest)
{
	if(_pRequest.uri.find("..") != std::string::npos)
		return GenerateErrorResponse("400 Bad Request", 400);

	if(_pRequest.uri == "/")
		_pRequest.uri = "/index.html";
	std::string filePath = "public" +_pRequest.uri;

	std::error_code error;
	if (!std::filesystem::is_regular_file(filePath, error))
		return GenerateErrorResponse("404 Not Found", 404);

	std::ifstream file(filePath, std::ios::binary);
	if (!file)
		return GenerateErrorResponse("404 Not Found", 404);

	HTTP::HTTPRESPONSE httpResponse;
	file.seekg(0, std::ios::end);
	const std::streamoff fileSize = file.tellg();
	if (fileSize < 0 || !std::in_range<std::streamsize>(fileSize) ||
		std::cmp_greater(fileSize, httpResponse.body.max_size()))
		return GenerateErrorResponse("500 Internal Server Error", 500);

	httpResponse.body.resize(static_cast<std::size_t>(fileSize));
	file.seekg(0, std::ios::beg);
	if (!file.read(httpResponse.body.data(), static_cast<std::streamsize>(fileSize)))
		return GenerateErrorResponse("500 Internal Server Error", 500);

	auto responseStream = MakeResponseStream();
	httpResponse.protocol = _pRequest.protocol;
	httpResponse.statusCodeNumber = 200;
	httpResponse.reasonPhrase = statusCode.at(httpResponse.statusCodeNumber);
	httpResponse.contentType = GetMimeType(filePath);
	responseStream << httpResponse.protocol <<" " <<httpResponse.statusCodeNumber<<" "<<httpResponse.reasonPhrase<<"\r\n";
	responseStream<<"Content-Type: "<<httpResponse.contentType<<"\r\n";
	responseStream<<"Content-Length: "<< httpResponse.body.size()<<"\r\n";
	responseStream<<"\r\n";
	responseStream<<httpResponse.body;
	return std::move(responseStream).str();
}

std::string HTTP::HandlePostRequest(HTTP::HTTPREQUEST _pRequest)
{
	HTTP::HTTPRESPONSE httpResponse;
	auto responseStream = MakeResponseStream();
	httpResponse.protocol = _pRequest.protocol;
	httpResponse.statusCodeNumber = 200;
	httpResponse.reasonPhrase = statusCode.at(httpResponse.statusCodeNumber);
	httpResponse.contentType = "text/html";
	httpResponse.body = std::move(_pRequest.body);
	responseStream << httpResponse.protocol <<" " <<httpResponse.statusCodeNumber<<" "<<httpResponse.reasonPhrase<<"\r\n";
	responseStream<<"Content-Type: "<<httpResponse.contentType<<"\r\n";
	responseStream<<"Content-Length: "<< httpResponse.body.size()<<"\r\n";
	responseStream<<"\r\n";
	responseStream<<httpResponse.body;
	return std::move(responseStream).str();
}

std::string HTTP::HandlePutRequest(HTTP::HTTPREQUEST _pRequest)
{

	//Process the data

	HTTP::HTTPRESPONSE httpResponse;
	auto responseStream = MakeResponseStream();
	httpResponse.protocol = _pRequest.protocol;
	httpResponse.statusCodeNumber = 200;
	httpResponse.reasonPhrase = statusCode.at(httpResponse.statusCodeNumber);
	httpResponse.contentType = "text/html";
	httpResponse.body = "<H1>Data Processed Successfully</H1>";
	responseStream << httpResponse.protocol <<" " <<httpResponse.statusCodeNumber<<" "<<httpResponse.reasonPhrase<<"\r\n";
	responseStream<<"Content-Type: "<<httpResponse.contentType<<"\r\n";
	responseStream<<"Content-Length: "<< httpResponse.body.size()<<"\r\n";
	responseStream<<"\r\n";
	responseStream<<httpResponse.body;
	std::string response = responseStream.str();
	return response;

}

std::string HTTP::HandleDeleteRequest(HTTP::HTTPREQUEST _pRequest)
{

	//Process the data

	HTTP::HTTPRESPONSE httpResponse;
	auto responseStream = MakeResponseStream();
	httpResponse.protocol = _pRequest.protocol;
	httpResponse.statusCodeNumber = 200;
	httpResponse.reasonPhrase = statusCode.at(httpResponse.statusCodeNumber);
	httpResponse.contentType = "text/html";
	httpResponse.body = "<H1>Data Processed Successfully</H1>";
	responseStream << httpResponse.protocol <<" " <<httpResponse.statusCodeNumber<<" "<<httpResponse.reasonPhrase<<"\r\n";
	responseStream<<"Content-Type: "<<httpResponse.contentType<<"\r\n";
	responseStream<<"Content-Length: "<< httpResponse.body.size()<<"\r\n";
	responseStream<<"\r\n";
	responseStream<<httpResponse.body;
	std::string response = responseStream.str();
	return response;

}


std::string HTTP::GenerateErrorResponse(std::string _pErrorMessage, int _pErrorCode)
{
	HTTP::HTTPRESPONSE httpResponse;
	auto responseStream = MakeResponseStream();
	httpResponse.protocol = "HTTP/1.1";
	httpResponse.statusCodeNumber =_pErrorCode;
	httpResponse.reasonPhrase = statusCode.at(httpResponse.statusCodeNumber);
	httpResponse.contentType = "text/html";
	httpResponse.body = _pErrorMessage;
	responseStream << httpResponse.protocol <<" " <<httpResponse.statusCodeNumber<<" "<<httpResponse.reasonPhrase<<"\r\n";
	responseStream<<"Content-Type: "<<httpResponse.contentType<<"\r\n";
	responseStream<<"Content-Length: "<< httpResponse.body.size()<<"\r\n";
	responseStream<<"\r\n";
	responseStream<<httpResponse.body;
	std::string response = responseStream.str();
	return response;


}

std::string HTTP::GetMimeType(std::string _pFilename)
{
	std::string fileExtention = _pFilename.substr(_pFilename.find_last_of(".") + 1);
	if(fileExtention == "html")
		return "text/html";
	else if(fileExtention == "css")
		return "text/css";
	else if (fileExtention == "js")
		return "application/javascript";
	else if (fileExtention  == "jpg" || fileExtention == "jpeg")
		return "image/jpeg";
	else if (fileExtention == "png")
		return "image/png";
	else if (fileExtention == "gif")
		return "image/gif";
	else return "application/octet-stream";
}
