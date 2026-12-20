#pragma once

#include "../Common/Protocol.h"
#include <Windows.h>
#include <cstdint>

// Trajna TCP veza izmedju dva replikatora.
// R1 (listen) slusa na peerPort, R2 (connect) se povezuje i ponovo
// pokusava na svakih 5 s. Vezu odrzava HEARTBEAT na 5 s; 15 s bez
// odgovora znaci prekid. Prijem obavlja nit TPeerRecv.
struct ReplikatorServer;
void OnPeerFrame(ReplikatorServer*, const ProtocolMessage&);
void OnPeerState(ReplikatorServer*, uint64_t session);

struct PeerConnection
{
    ReplikatorServer* server = nullptr;
    uint64_t generation = 0;
    SOCKET handshakeSocket = INVALID_SOCKET; // PeerStop can interrupt HELLO before publication.
    SOCKET peerSocket = INVALID_SOCKET;
    SOCKET listenSocket = INVALID_SOCKET;

    HANDLE thread = nullptr;
    CRITICAL_SECTION sendLock{};   // CS_peerSend

    volatile LONG running = 0;

    bool connector = false;
    uint16_t peerPort = 6001;
    char peerIp[64]{};
};

// Pokrece peer vezu. connector=false: slusa na peerPort;
// connector=true: povezuje se na peerIp:peerPort. Vraca false pri gresci.
bool PeerStart(
    PeerConnection* peer,
    bool connector,
    const char* peerIp,
    uint16_t peerPort
);

// Salje celu poruku drugom replikatoru pod CS_peerSend.
// Vraca false ako veza trenutno ne postoji ili slanje ne uspe.
bool PeerSend(
    PeerConnection* peer,
    const ProtocolMessage& message, uint64_t expectedSession = 0
);

// Zaustavlja TPeerRecv, zatvara sokete i oslobadja resurse.
void PeerStop(PeerConnection* peer);
