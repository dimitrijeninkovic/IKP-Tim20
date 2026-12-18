#include <iostream>
#include <string>
#include <cstdlib>

#include "../ClientLib/ClientLib.h"

// Callback koji se izvrsava kada stignu podaci.
void ReceiveData(void* data, int dataSize)
{
    std::cout << "\n[RECEIVED] ";

    if (dataSize > 0)
    {
        std::cout.write(
            static_cast<const char*>(data),
            dataSize);
    }

    std::cout << "\n";
}

int main(int argc, char* argv[])
{
    if (argc != 2)
    {
        std::cout << "Usage: ClientLibTests.exe <port>\n";
        return 1;
    }

    int port = std::atoi(argv[1]);

    if (port <= 0 || port > 65535)
        return 1;

    SetReceiveCallback(ReceiveData);

    if (!ClientLibConnect("127.0.0.1",
        static_cast<std::uint16_t>(port)))
    {
        std::cout << "Connection failed.\n";
        return 1;
    }

    if (!RegisterService(5))
    {
        std::cout << "Registration failed.\n";
        ClientLibDisconnect();
        return 1;
    }

    std::cout << "Service 5 registered.\n";
    std::cout << "Enter message or 'exit' to quit.\n";

    std::string message;

    while (std::getline(std::cin, message))
    {
        if (message == "exit")
            break;

        int status = SendData(
            5,
            message.data(),
            static_cast<int>(message.size()),
            MODE_SYNC);

        std::cout << "SendData status: " << status << "\n";
    }

    ClientLibDisconnect();

    std::cout << "Disconnected.\n";

    return 0;
}