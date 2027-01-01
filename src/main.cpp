#include <iostream>
#include <string>
#include <cstring>
#include <thread>
#include <utility>
#include "server.h"
#include "http.h"
#include "logger.h"

Networking::Server server(80, Networking::ServerType::IPv4);

void HandleClientConnection(Networking::ClientConnection _pClient)
{// Read the incoming request
		std::string request = &server.Receive(_pClient)[0];
		HTTP::HTTPREQUEST httpRequest = HTTP::ParseHttpRequest(std::move(request));
		std::string ip = server.GetClientIPAddress(_pClient);
		//Log the http request
		server.LogToFile(
				"Client IP: " + ip +
				" - Request: " + httpRequest.method + " " + httpRequest.uri +
				" - HTTP version: " +httpRequest.protocol);
		// Send a response to the client
		std::string response = HTTP::GenerateResponse(std::move(httpRequest));
		server.Send(&response[0], _pClient);
		server.DisconnectClient(_pClient);
	

}

int main(){

 
	if(server.ServerIsRunning()) {
		std::cout<<"Server Initalized"<<std::endl;
	}
	else {
		std::cout<<"Failed to initialize server"<<std::endl;
		return 1;
	}

	while (true) {
		// Accept a client connection
		Networking::ClientConnection client = server.Accept();
		std::thread clientThread(HandleClientConnection, client);
		clientThread.detach();
	}

	return 0;
}
