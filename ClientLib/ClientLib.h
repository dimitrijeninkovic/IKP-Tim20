#pragma once

#include <cstdint>

// SYNC ceka rezultat isporuke; ASYNC predaje kopiju podataka u red.
constexpr int MODE_SYNC = 1;
constexpr int MODE_ASYNC = 2;

enum ClientStatus
{
    CLIENT_OK = 0,                  // Potvrdjena uspesna isporuka.
    CLIENT_OK_QUEUED = 1,           // Prihvaceno u red, nije potvrda isporuke.
    CLIENT_ALREADY_REGISTERED = 2,
    CLIENT_INVALID_ARGUMENT = 3,
    CLIENT_MESSAGE_TOO_LARGE = 4,
    CLIENT_QUEUE_FULL = 5,
    CLIENT_TIMEOUT = 6,
    CLIENT_CONNECTION_LOST = 7,
    CLIENT_SERVICE_NOT_FOUND = 8,
    CLIENT_SERVICE_DISCONNECTED = 9,
    CLIENT_PROTOCOL_ERROR = 10,
    CLIENT_NOT_REGISTERED = 11,
    CLIENT_INTERNAL_ERROR = 12
};

// Jedna instanca biblioteke po procesu: jedna aktivna lokalna konekcija
// i jedan registrovani servis. Preporuceni redosled je Connect, Register,
// SendData, Disconnect, uz postavljanje callback funkcija pre Connect.
//
// Callback funkcije se izvrsavaju na internim nitima biblioteke.
// Ne blokirati ih dugim operacijama i ne pozivati iz njih Connect,
// RegisterService, SendData, SendDataTracked ili ClientLibDisconnect.
// Aplikacija sama sinhronizuje pristup svojim deljenim podacima.

// data je pozajmljen bafer, vazeci samo tokom callback poziva.
// Ako su podaci potrebni kasnije, aplikacija mora napraviti kopiju.
// Velicina je u bajtovima; za praznu poruku data moze biti nullptr.
// ACK se salje tek nakon uspesnog povratka iz callback funkcije.
using ReceiveCallback = void (*)(void*, int);

// Rezultat prethodno prihvacenog ASYNC zahteva: requestId i ClientStatus.
// Pozivi mogu doci sa razlicitih internih niti, a rezultat moze stici
// i pre povratka iz SendDataTracked. Redosled rezultata nije garantovan.
// CLIENT_OK znaci potvrdu isporuke; timeout nije dokaz da poruka nije stigla.
using AsyncResultCallback = void (*)(std::uint32_t, int);

// Obavezno za ASYNC slanje. Postaviti pre Connect ili nakon Disconnect.
// Poziv tokom rada ASYNC niti ne menja registrovani callback.
void SetAsyncResultCallback(AsyncResultCallback callback);

// Uspostavlja vezu sa lokalnim replikatorom (IPv4 adresa i nenulti port)
// i pokrece prijemnu i ASYNC nit. true ne znaci da je servis registrovan.
// Nakon gubitka veze pozvati Disconnect pre novog Connect.
bool ClientLibConnect(const char* ip, std::uint16_t port);

// Registruje pozitivan serviceId. true znaci da su primljeni ACK
// registracije i pocetno stanje peer veze (peer moze biti nedostupan).
// Jedan servis po konekciji; za promenu servisa ponovo uspostaviti vezu.
bool RegisterService(int serviceId);

// Postavlja funkciju koja obradjuje dolazne podatke.
// Preporuceno pre Connect; nullptr znaci da nema obrade dolaznih poruka.
// Zamena callback-a ne prekida poziv koji je vec zapoceo.
void SetReceiveCallback(ReceiveCallback callback);

// serviceId mora odgovarati lokalno registrovanom servisu.
// dataSize: 0..65536 bajtova; nullptr je dozvoljen samo za velicinu 0.
// SYNC: data mora ostati vazeci do povratka; CLIENT_OK oznacava
//   potvrdu nakon obrade na udaljenoj strani. Rok od 5 s obuhvata
//   cekanje prava slanja, TCP slanje i cekanje potvrde na aktivnoj vezi.
// ASYNC: kopira podatke pre povratka; CLIENT_OK_QUEUED znaci prihvatanje
//   u red. Konacni rezultat stize kroz AsyncResultCallback.
// Ostale povratne vrednosti su ClientStatus kodovi greske.
// Gubitak veze ili istek vremena ne predstavlja dokaz neisporuke;
// biblioteka ne garantuje automatsko ponovno slanje.
int SendData(int serviceId, void* data, int dataSize, int mode);

// Dijagnosticka varijanta: vraca ID prihvacenog ASYNC zahteva.
// Ako requestId nije nullptr, za SYNC ili neprihvacen zahtev ostaje 0.
// ID je jedinstven u okviru konekcije, ne kroz vise konekcija.
int SendDataTracked(int serviceId, void* data, int dataSize, int mode,
    std::uint32_t* requestId);

// Zaustavlja prihvatanje ASYNC zahteva, otkazuje nezavrsene zahteve,
// pokusava odjavu servisa i ceka zavrsetak internih niti.
// Ne garantuje isporuku svih poruka iz reda pre gasenja.
// Bezbedan je ponovni poziv nakon zavrsenog Disconnect.
void ClientLibDisconnect();

// Dijagnosticki podaci asinhronog kruznog reda.
struct AsyncQueueMetrics
{
    bool enabled;

    std::uint32_t initialCapacity;
    std::uint32_t currentCapacity;
    std::uint32_t peakCapacity;

    std::uint32_t currentCount;
    std::uint32_t peakCount;

    std::uint64_t currentBytes;
    std::uint64_t peakBytes;

    std::uint32_t growCount;
    std::uint32_t shrinkCount;

    std::uint32_t eventCount;
    std::uint32_t droppedEvents;

    std::uint64_t elapsedMs;
};

struct AsyncQueueResizeEvent
{
    std::uint64_t timestampMs;

    std::uint32_t oldCapacity;
    std::uint32_t newCapacity;
    std::uint32_t count;

    std::uint64_t queuedBytes;

    int type; // 0 = pocetno stanje, 1 = rast, -1 = smanjenje kapaciteta.
};

// Pocetak novog intervala merenja: resetuje statistiku i listu dogadjaja,
// ali ne prazni red niti menja podatke koji cekaju slanje.
void ResetAsyncQueueMetrics();
// Vraca kopiju trenutne statistike i stanja reda (ne referencu).
AsyncQueueMetrics GetAsyncQueueMetrics();

// Cita zabelezeni dogadjaj po indeksu (0..eventCount-1).
// false za nevalidan indeks ili nullptr; dodatni dogadjaji mogu biti
// izostavljeni iz ogranicenog dijagnostickog bafera (droppedEvents).
bool GetAsyncQueueResizeEvent(
    std::uint32_t index,
    AsyncQueueResizeEvent* event);
