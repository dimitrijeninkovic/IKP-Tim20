#include <iostream>
#include "../ClientLib/ClientLib.h"

int main()
{
    if (!ClientLibConnect("127.0.0.1", 5001))
    {
        std::cout << "TCP connection failed.\n";
        return 1;
    }

    std::cout << "Connected to replicator.\n";

    if (!RegisterService(5))
    {
        std::cout << "Registration failed.\n";
        ClientLibDisconnect();
        return 1;
    }

    std::cout << "Service 5 registered successfully.\n";
    std::cout << "Press ENTER to unregister.\n";

    std::cin.get();

    ClientLibDisconnect();

    std::cout << "Disconnected.\n";
    return 0;
}