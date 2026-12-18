#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <winsock2.h>
#include <cstdint>
#include <cstddef>

// Hash mapa registracija: serviceId -> SOCKET lokalnog procesa.
// Kolizije se resavaju ulancavanjem (povezane liste po korpi).
// Mapa NE zatvara sokete i NIJE thread-safe; pozivalac je stiti (CS_registry).

#define HASHMAP_INITIAL_CAPACITY 16

struct HashMapNode
{
    int32_t serviceId;
    SOCKET socket;
    HashMapNode* next;
};

struct HashMap
{
    HashMapNode** buckets;
    size_t bucketCount;
    size_t count;
};

// Inicijalizuje praznu mapu sa HASHMAP_INITIAL_CAPACITY korpi.
// map mora biti nulovana (HashMap map{}). Vraca false pri gresci.
bool HashMapInit(HashMap* map);

// Dodaje registraciju. Vraca false ako ID vec postoji, socket je
// INVALID_SOCKET ili alokacija ne uspe. Prosiruje mapu iznad 75% popunjenosti.
bool HashMapInsert(
    HashMap* map,
    int32_t serviceId,
    SOCKET socket
);

// Trazi serviceId; ako postoji, upisuje socket u *outSocket i vraca true.
bool HashMapFind(
    const HashMap* map,
    int32_t serviceId,
    SOCKET* outSocket
);

// Uklanja registraciju. Vraca false ako serviceId ne postoji.
bool HashMapRemove(HashMap* map, int32_t serviceId);

// Oslobadja sve cvorove i korpe; posle poziva mapa se moze ponovo inicijalizovati.
void HashMapDestroy(HashMap* map);
