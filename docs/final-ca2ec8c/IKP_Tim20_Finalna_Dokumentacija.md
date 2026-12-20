Univerzitet u Novom Sadu
Fakultet tehničkih nauka

Industrijski komunikacioni protokoli

PROJEKAT 20

Sinhrona i asinhrona replikacija

Završna projektna dokumentacija

Tim 20
Dimitrije Ninković — PR84/2023
Mladen Kovačević — PR85/2023

Novi Sad, 20. decembar 2026.

Referentna verzija implementacije: ca2ec8c

# 1. Uvod

Cilj projekta je implementacija servisa za replikaciju podataka između dva replikatora. Lokalni proces se registruje pozitivnim ID-jem servisa; podatke prima proces registrovan pod istim ID-jem na drugom replikatoru. Podržani su sinhroni i asinhroni način slanja, kao i prijem putem callback funkcije. Komunikacija je dvosmerna.

Implementacija je napisana u C++ za Windows, uz WinSock2 za TCP komunikaciju i Win32 mehanizme za izvršavanje i sinhronizaciju niti. Zajedničke strukture podataka i rad sa protokolom izdvojeni su u biblioteku Common, a klijentski interfejs u ClientLib. Python i PowerShell služe isključivo za automatizaciju testova i merenja.

U sinhronom režimu aplikacija čeka potvrdu izvršenog prijemnog callback-a ili grešku. U asinhronom režimu aplikacija predaje kopiju podataka internom kružnom redu i dobija rezultat prijema u red; konačan rezultat isporuke saopštava se naknadno. Proširiv i smanjiv kružni red omogućava prilagođavanje opterećenju uz ograničenje memorije.

## Sadržaj

| Poglavlje | Strana |
| --- | --- |
| 1. Uvod | 2 |
| 2. Dizajn | 3–10 |
| 3. Strukture podataka | 11–13 |
| 4. Rezultati testiranja | 14–22 |
| 5. Zaključak | 23 |
| 6. Potencijalna unapređenja | 23 |

Dokument opisuje stanje integrisane implementacije na commit-u ca2ec8c5b05ccb5a85dedbfcbd157f424c291a3c. Priloženi CSV izlazi klijentske validacije i stress testa ne sadrže identifikator commita. Rezultati su evidentirani u završnoj integracionoj proveri. Serverska UMDH i ciklična merenja identifikovana su kao rezultati na verziji ca2ec8c.

# 2. Dizajn

## 2.1. Arhitektura i komponente

Servis se sastoji od dva ravnopravna replikatora povezana trajnom TCP vezom. R1 prihvata peer vezu, a R2 je inicira; to ne ograničava smer replikacije. Svaki replikator nezavisno prihvata lokalne klijente, registruje ih i prosleđuje poruke na osnovu ID-ja.

![Slika 1. Dijagram komponenti i komunikacionih veza (primer servisa 5).](diagrams/components.png)

| Komponenta | Odgovornost |
| --- | --- |
| Proces / ClientLib | Aplikacioni API, slanje, prijem i potvrde; Proces.exe služi demonstraciji. |
| Common | TCP, binarni protokol, HashMap i CircularQueue. |
| Replikator | Registar servisa, peer veza, rutiranje, PendingTable, rokovi i gašenje. |
| Testni projekti i skripte | C++ testovi struktura i protokola; integracioni testovi, benchmark, UMDH i monitoring. |

Razdvajanje transporta, aplikacije i replikatora sprečava dupliranje protokola i omogućava nezavisnu proveru struktura. Testna topologija koristi loopback 127.0.0.1 i lokalne portove; konzolna demonstracija koristi 5001/5002 i peer port 6001.

# 2.2. Aplikacioni interfejs i protokol

| Funkcija | Semantika |
| --- | --- |
| ClientLibConnect(ip, port) | Otvara TCP vezu i pokreće radne niti. |
| RegisterService(int serviceId) | Jedna registracija po vezi; čeka ACK i početno stanje peer veze. |
| SendData(serviceId, data, dataSize, mode) | MODE_SYNC = 1, MODE_ASYNC = 2; veličina 0–65.536 B. |
| SetReceiveCallback / ReceiveData(void*, int) | Poziv primaoca; ACK posle izvršavanja; memorija važi tokom callback-a. |
| SetAsyncResultCallback | Konačan status ASYNC zahteva i requestId. |
| ClientLibDisconnect() | Zaustavlja radne niti, odjavljuje servis kada je moguće i oslobađa resurse. |

TCP je tok bajtova, pa poruke imaju 4 B dužine tela, 14 B zaglavlja (type: 1, serviceId: 4, requestId: 4, dataSize: 4, status: 1) i payload do 65.536 B. Višebajtna polja su u mrežnom redosledu. Nepodudarne dužine, nedozvoljeni tipovi i neispravna peer obaveštenja se odbijaju.

| ID | Tip | Smer i namena |
| --- | --- | --- |
| 1 | REGISTER | Klijent → lokalni R: registracija servisa. |
| 2 / 3 | DATA_SYNC / DATA_ASYNC | Klijent → R; R → peer: zahtev za isporuku. |
| 4 | DELIVER | R → lokalni primalac: podaci za callback. |
| 5 / 6 | ACK / ERROR_RESPONSE | Klijent ↔ R; R ↔ peer: rezultat zahteva. |
| 7 / 8 | HELLO / HEARTBEAT | R ↔ peer: sesija, PING/PONG. |
| 9 | UNREGISTER | Klijent → R: odjava. |
| 10 | Rezervisano | Nije validan tip poruke. |
| 11 / 12 | PEER_DOWN / PEER_UP | R → lokalni klijent: stanje peer veze. |

serviceId identifikuje servis, requestId povezuje zahtev sa odgovorom (prevodi se pri prosleđivanju), dataSize označava broj bajtova payload-a, a status kod ishoda ili kontrolno stanje. PEER_UP/DOWN imaju requestId = 0 i nemaju payload.

Statusi ClientStatus: 0 OK, 1 OK_QUEUED, 2 ALREADY_REGISTERED, 3 INVALID_ARGUMENT, 4 MESSAGE_TOO_LARGE, 5 QUEUE_FULL, 6 TIMEOUT, 7 CONNECTION_LOST, 8 SERVICE_NOT_FOUND, 9 SERVICE_DISCONNECTED, 10 PROTOCOL_ERROR, 11 NOT_REGISTERED, 12 INTERNAL_ERROR.

# 2.3. Niti, sinhronizacija i životni ciklus

![Slika 2. Odgovornosti niti i sinhronizacija zajedničkog stanja.](diagrams/threads.png)

Na klijentu aplikaciona nit poziva API; TClientRecv je jedini čitač lokalnog TCP soketa, a TAsyncSend šalje iz reda. TAccept pokreće TClientHandler po lokalnoj vezi. TPeerRecv upravlja peer prijemom, heartbeat-om i ponovnim povezivanjem; glavna serverska nit proverava rokove i gašenje.

| Brava | Šta štiti / zašto |
| --- | --- |
| g_stateLock (SRWLOCK) | Stanje veze, servis i peer generacija; SYNC lista čekanja i završavanje zahteva. |
| g_sendLock / g_lifecycleLock | Serijalizacija slanja TCP okvira; koordinacija Connect, Register, SendData i Disconnect. |
| g_asyncLock (SRWLOCK) | Kružni red, ASYNC zahtevi u letu, stanje i statistika reda. |
| registryLock (CRITICAL_SECTION) | HashMap, PendingTable, registracije i peer sesija; lookup i izdvajanje zahteva su atomski. |
| sendLock (klijent / peer) | Serijalizacija slanja i zaštita odgovarajuće veze. |

RegistryLock se oslobađa pre mrežnog I/O-a. Referenca na ClientContext čuva odabrani kontekst dok se rutira poruka; generacija registracije i peer sesije sprečavaju isporuku zastarelom kontekstu. Gašenje otkazuje nezavršene zahteve, zaustavlja i čeka niti, zatvara sokete i handle-ove i oslobađa strukture. Callback funkcije ne smeju pozivati blokirajući API biblioteke.

# 2.4. Tok sinhrone replikacije

SendData(MODE_SYNC) proverava argumente, registraciju i dostupnost peer veze. SendAndWait dodaje PendingRequest u listu čekanja, dodeljuje jedinstven requestId u okviru konekcije i šalje DATA_SYNC. Aplikaciona nit ostaje blokirana dok se zahtev ne završi.

![Slika 3. Sekvenca uspešnog SYNC slanja; prikazane su logičke poruke, ne pojedinačni TCP segmenti.](diagrams/sync_sequence.png)

## Obrada i potvrda

R1 proverava vlasništvo servisa i u PendingTable upisuje preslikavanje ID-ja. R2 pronalazi lokalni proces istog serviceId-ja, vodi svoj Pending zapis i šalje DELIVER. TClientRecv na primaocu poziva ReceiveData; po povratku šalje ACK ili ERROR_RESPONSE ako obrada ne uspe. Oba replikatora razrešavaju svoje ID-jeve i vraćaju rezultat, a TClientRecv pošiljaoca signalizira event zahteva.

## Rok i neuspeh

Rok od 5 s obuhvata čekanje prava slanja, TCP slanje (ProtocolSendUntil) i čekanje potvrde. Ako rok istekne, zahtev se uklanja iz liste; zakašnjela potvrda ne završava drugi zahtev. Pri gubitku veze vraća se greška CONNECTION_LOST. TIMEOUT ne dokazuje da podaci nisu stigli do primaoca; automatski retry nije garantovan.

# 2.5. Tok asinhrone replikacije

SendData(MODE_ASYNC) kopira sadržaj u CircularQueue preko AsyncEnqueue. Povratni CLIENT_OK_QUEUED označava prijem u red, ne isporuku na drugu stranu. Korisnik može odmah nastaviti izvršavanje i osloboditi svoj originalni bafer.

![Slika 4. Tipična sekvenca uspešnog ASYNC slanja; rezultat može stići već pre povratka iz poziva.](diagrams/async_sequence.png)

## Odloženo slanje i ishod

TAsyncSend čeka semafor, uklanja poruku iz reda, prebacuje vlasništvo bafera u AsyncPending i šalje DATA_ASYNC. Do 64 poruke može biti istovremeno u letu; rok pojedinačnog zahteva je 5 s od prelaska u skup zahteva u letu, a ne od upisa u red. Dalja isporuka i ACK prate isti put kao SYNC.

Handler odgovora i obrada isteka pozivaju AsyncResultCallback(requestId, status) i oslobađaju završene poruke. Rezultati ne moraju doći redom; FIFO se odnosi na red predaje worker-u. Ako je red pun, API vraća QUEUE_FULL, a pri prekidu peer veze nezavršeni zahtevi dobijaju grešku. Nema automatskog ponovnog slanja.

# 2.6. Konfiguracija i ponašanje pri prekidu

| Parametar | Vrednost | Mesto / uloga |
| --- | --- | --- |
| Maksimalan payload | 65.536 B | Common/Protocol.h |
| SYNC rok | 5 s | ClientLib.cpp; slanje i čekanje ACK-a |
| ASYNC rok / zahtevi u letu | 5 s / 64 | AsyncSender.cpp; nakon dequeue-a |
| Serverski rok zahteva | 5 s | Replikator.cpp; Pending zapis |
| Heartbeat / peer timeout | 5 s / 15 s | PeerConnection.cpp; validan PONG |
| Reconnect / peer I/O timeout | 5 s / 2 s | PeerConnection.cpp; ponovni pokušaj i I/O |
| Početni / maksimalni red | 16 / 4.096 | CircularQueue.h; elementi |
| Maks. payload u redu | 16 MiB | CircularQueue.h; queuedBytes |
| HashMap / PendingTable | 16 / 1.024 | Početne korpe mape / fiksne korpe pending tabele |
| Primer portova | 5001, 5002 / 6001 | Lokalni klijentski / peer port |

## Kontrola veze

R1 sluša, R2 uspostavlja trajnu peer vezu i po prekidu periodično pokušava ponovno povezivanje. HELLO uspostavlja sesiju; heartbeat koristi PING/PONG. Prijem okvira koristi apsolutni rok vezan za poslednji validan PONG, pa ni nepotpun okvir ne produžava rok od 15 s.

Promena peer sesije oslobađa zahteve prethodne sesije i obaveštava lokalne klijente preko PEER_DOWN/PEER_UP. Lokalna registracija ostaje aktivna ako klijent nije prekinuo svoju vezu. Time je moguć rad posle reconnect-a bez ponovne registracije.

## Dorada tokom završne integracije

U završnoj verziji Proces.exe koristi ClientLib za stvarno SYNC/ASYNC slanje i prijem, a ne samo registraciju. Regresionim testovima provereni su i apsolutni SYNC rok pri usporenom TCP prijemu, heartbeat pri nepotpunom PONG-u i prekid HELLO-a tokom gašenja. Ove dorade su deo referentnog koda, a ne dodatni zahtevi za buduću implementaciju.

# 2.7. Usaglašavanje dizajna i implementacije

Završna implementacija zadržava osnovnu arhitekturu i funkcionalne zahteve konačnog dizajna. Tokom razvoja prilagođeni su pojedini detalji protokola, API-ja, sinhronizacije i testiranja. Tabela navodi razlike u odnosu na dokument Konačni dizajn i osnova za implementaciju (odeljci 4–7, 11 i 12).

| Oblast | Konačni dizajn | Realizacija |
| --- | --- | --- |
| Tipovi poruka | REGISTER=1, UNREGISTER=2, DATA_SYNC=3, DATA_ASYNC=4, DELIVER=5, ACK=6, ERROR=7, HELLO=8, PING=9, PONG=10, PEER_DOWN=11. | REGISTER=1, DATA_SYNC=2, DATA_ASYNC=3, DELIVER=4, ACK=5, ERROR_RESPONSE=6, HELLO=7, HEARTBEAT=8, UNREGISTER=9, PEER_DOWN=11, PEER_UP=12; 10 je rezervisano. |
| Peer kontrola | Odvojeni PING i PONG; obaveštenje PEER_DOWN. | Jedan HEARTBEAT tip sa statusom 0 za PING i 1 za PONG; PEER_UP javlja oporavak veze bez ponovne registracije. |
| Peer niti | TPeerConn za uspostavljanje veze i TPeerRecv za prijem. | TPeerRecv objedinjuje prijem, heartbeat i reconnect. |
| Zaključavanje | Odvojene kritične sekcije registra i pending tabele. | Jedan registryLock štiti registar, PendingTable i pripadajuće stanje; klijentske brave koriste i SRWLOCK. |
| Registracija | RegisterService otvara vezu po potrebi. | Eksplicitan ClientLibConnect pre RegisterService; veze i registracija imaju odvojene životne cikluse. |
| Praćenje zahteva | Opcioni prošireni API SendDataEx. | SendDataTracked daje requestId za praćenje, uz SetAsyncResultCallback za konačni ishod ASYNC zahteva. |
| Benchmark | Predlog veličina 64, 1.024 i 65.536 B i više obima serija. | Dokumentovani završni stress benchmark: 64 i 65.536 B, oba režima, 3 × 10.000 po scenariju. Dinamički red i UMDH testirani su zasebno. |

Tabela predstavlja razlike u odnosu na polazni dokument. Brojevi tipova i organizacija niti u dijagramima i tabelama završne dokumentacije usklađeni su sa implementacijom.

# 2.8. Izgradnja i demonstracija

Otvoriti IKP-Tim20.slnx u Visual Studio-u (testirano sa Visual Studio 2026, MSVC v145 i Windows SDK). Iz Developer PowerShell-a u korenu repozitorijuma izgraditi Release x64 konfiguraciju:


```powershell
msbuild .\IKP-Tim20.slnx /t:Rebuild /p:Configuration=Release /p:Platform=x64 /m
```

Pokrenuti dve konzole replikatora i sačekati uspostavljanje peer veze na portu 6001:


```powershell
Start-Process ".\x64\Release\Replikator.exe" -ArgumentList "5001","listen"
Start-Process ".\x64\Release\Replikator.exe" -ArgumentList "5002","connect","127.0.0.1"
```

Pokrenuti dva lokalna procesa sa istim ID-jem servisa:


```powershell
Start-Process ".\x64\Release\Proces.exe" -ArgumentList "5001","5"
Start-Process ".\x64\Release\Proces.exe" -ArgumentList "5002","5"
```

| U konzoli Proces A | Očekivano ponašanje |
| --- | --- |
| sync Zdravo | Proces B prikazuje [RECEIVED]; A prikazuje [SYNC RESULT] status=0 (OK). |
| async Test asinhrone replikacije | A dobija status=1 (OK_QUEUED); B prima poruku i A dobija konačan status=0 (OK). |
| Ponoviti u Proces B | Isti postupak u obrnutom smeru. |
| exit / Q | Prvo exit u oba procesa, zatim Q u konzolama replikatora. |

## Automatizovane provere

Python 3.9.13 korišćen je za testiranje. Za serverske testove resursa potreban je psutil; za UMDH i GFlags potrebni su Debugging Tools for Windows x64, PDB simboli i administratorska konzola. Pre automatizovanih testova ugasiti ručno pokrenute procese.


```powershell
python -B .\tests\proces_demo_test.py --configuration Release
python -B .\tests\run_client_validation.py --configuration Release
python -B .\tests\run_monitored_stress.py --configuration Release `
  --count 10000 --repeats 3 --seconds 120
```

Potpuna lista Debug, Release i instrumentisanih UMDH komandi nalazi se u README.md. Testni izlazi se čuvaju u measurements/; završni dokazi u docs/final-ca2ec8c/validation/.

# 3. Strukture podataka

## 3.1. CircularQueue (Common)

Kružni red je sopstveni dinamički niz QueueMessage elemenata. Svaki element čuva serviceId, requestId, dataSize i pokazivač na kopiju payload-a. Head označava sledeći element za čitanje, tail mesto upisa, count broj poruka, capacity broj slotova, a queuedBytes zbir veličina payload-a. Indeksi kruže modulo kapaciteta.

![Slika 5. Primer FIFO reda sa prelomom indeksa na kraju niza.](diagrams/circular_queue.png)

| Funkcija | Namena |
| --- | --- |
| CircularQueueInit / Destroy | Alokacija početnog niza / oslobađanje postojećih poruka i niza. |
| CircularQueueEnqueue | Provera limita, po potrebi rast, kopiranje payload-a i upis na tail. |
| CircularQueueDequeue | Izdvajanje elementa sa head-a, promena broja i eventualno smanjivanje kapaciteta. |
| CircularQueueFreeMessage | Oslobađa payload prethodno izdvojene poruke. |

Kada se red napuni, kapacitet se udvostručuje do 4.096. Kada count padne strogo ispod četvrtine, može se prepoloviti, ne ispod 16. Resize prenosi elemente u logičkom FIFO redosledu, uključujući wraparound. Red može čuvati najviše 16 MiB payload-a; zahtev iznad limita se odbija. Izvan reda, ASYNC zahtevi u letu imaju zasebno vlasništvo bafera.

Uobičajeni enqueue/dequeue je O(1) u broju elemenata (uz O(veličina poruke) za kopiranje pri upisu); resize je O(n). Pozivalac obezbeđuje sinhronizaciju: g_asyncLock u AsyncSender-u.

## Provera ispravnosti

DataStructureTests proverava FIFO, wraparound, udvostručavanje i strogi prag smanjivanja, ograničenje 16 MiB, ponovno korišćenje posle oslobađanja i prazne poruke. Stress test 2 dodatno proverava realan red: rast 16 → 1.024, smanjenje na 16 i verifikaciju svih 1.000 poruka.

# 3.2. HashMap (Common)

HashMap predstavlja registar lokalnih servisa: serviceId → SOCKET. Koristi niz korpi i ulančane čvorove HashMapNode. Početni broj korpi je 16, a kolizije se rešavaju ulančavanjem. Pri popunjenosti iznad 75% vrši se proširivanje i ponovna raspodela čvorova (rehash).

![Slika 6. Primer korpi i lanca čvorova u sopstvenoj hash mapi.](diagrams/hash_map.png)

| Funkcija | Namena |
| --- | --- |
| HashMapInit / Destroy | Inicijalizuje korpe; oslobađa sve čvorove i korpe. |
| HashMapInsert | Dodaje servis i soket; odbija duplikat, INVALID_SOCKET ili neuspelu alokaciju. |
| HashMapFind | Traži servis i vraća odgovarajući soket ako postoji. |
| HashMapRemove | Uklanja konkretan servis iz lanca. |

Prosečno vreme pristupa, uz dobru raspodelu, iznosi O(1), a najgore O(n) kada mnogo ključeva završi u jednoj korpi. Rehash je O(n). Mapa upravlja memorijom svojih čvorova, ali ne zatvara sokete; njihov životni ciklus vodi Replikator.

U replikatoru Lookup najpre koristi HashMapFind, zatim traži ClientContext u ulančanoj listi registrovanih klijenata na osnovu soketa. Zbog tog drugog koraka, ukupna pretraga pri rutiranju može biti O(n), iako sama hash mapa prosečno daje O(1). Direktno čuvanje konteksta umesto soketa moglo bi ukloniti linearni korak uz očuvanje zaštite životnog ciklusa klijenta.

HashMap nije samostalno thread-safe: registryLock u replikatoru usklađuje registraciju/odjavu, pretragu i promene PendingTable. Zahtev za isti ID na istom replikatoru se odbija, dok se isti servis na drugom replikatoru koristi za međusobnu replikaciju.

## Provera ispravnosti

HashMapTests proverava osnovne operacije, duplikate, kolizije i rast registra. registration_test.py dodatno proverava registraciju i odjavu živih procesa, vlasništvo nad ID-jem i čišćenje pri prekidu veze. lifecycle_test.py obuhvata cikluse registracija i stabilnost resursa.

# 3.3. PendingTable (Replikator) i pomoćne liste

PendingTable povezuje zahtev koji je replikator primio sa zahtevom koji je prosledio. Ima 1.024 korpe sa lancima Pending čvorova. Ključ uključuje smer (ToPeer ili ToClient), servis i requestId. Čvor čuva originalni i prosleđeni ID, klijentski kontekst, peer sesiju, rok i generaciju registracije.

![Slika 7. Povezivanje zahteva i njegovog završetka.](diagrams/pending_table.png)

| Funkcija | Namena |
| --- | --- |
| AllocateId | Dodeljuje prosleđeni ID; monoton brojač po smeru i korpi. |
| Find / Insert | Pretraga po originalnom ili prosleđenom ID-ju; unos mapiranja. |
| Take | Izdvaja jedan čvor, prenosi ga pozivaocu. |
| Extract | Izdvaja čvorove po klijentu, sesiji ili isteku roka. |

Brava registryLock čini proveru, unos i izdvajanje atomskim. Samo nit koja izdvoji odgovarajući čvor završava taj zahtev. Complete obrađuje odgovor, a ExpireRequests i promena peer sesije izdvajaju istekle ili izgubljene zahteve. Pristup zavisi od dužine lanca (prosečno O(1) pri dobroj raspodeli; najgore O(n)); Extract obilazi korpe i čvorove.

Pomoćne sopstvene ulančane liste: PendingRequest (SYNC event i status), AsyncPending (bafer i rok zahteva u letu), ClientContext (soket, nit, registracija i reference). Klijentske liste zaštićene su g_stateLock ili g_asyncLock; serverski životni ciklus konteksta kontroliše replikator.

## Provera ispravnosti

PendingTableTests pokriva pet grupa testova, uključujući 10.000 istovremeno evidentiranih zahteva. forwarding_test.py i sync_timeout_test.py proveravaju potvrde, prekide i zakašnjele odgovore; peer_test.py proverava promenu sesije. Ključne strukture su izrađene bez STL kontejnera. STL string i mutex u Proces.exe služe konzolnom unosu i ispisu.

# 4. Rezultati testiranja

## 4.1. Funkcionalne provere

Izvršeni su Debug i Release x64 build-ovi i C++ testovi struktura i TCP protokola. Automatizovani Python testovi proveravaju ponašanje stvarnih procesa kroz TCP, a Proces.exe proverava aplikacioni API izvan testnog klijenta. U nastavku su rezultati završnog testiranja; dokazi iz dostavljenih CSV i log fajlova nalaze se u validation/.

| Test / skup | Rezultat |
| --- | --- |
| DataStructureTests, HashMapTests, PendingTableTests, TcpProtocolTests | PASS; FIFO, resize, duplikati/kolizije, pending ID-jevi, neispravni TCP okviri i apsolutni rok slanja. |
| registration_test, peer_test, peer_state_test, forwarding_test | PASS; registracija, peer stanje, heartbeat, reconnect, potvrde, greške i dvosmerno rutiranje. |
| proces_demo_test | PASS; servisi 5 i 8, SYNC i ASYNC u oba smera, odsutan servis i gašenje. |
| sync_timeout_test | PASS; izostanak ACK 5,016 s, blokirani TCP prijem 4,922 s; kasni ACK ne utiče na naredni zahtev. |
| run_client_validation (10 testova) | 10/10 PASS; sve 4 serije po 10.000 poruka, 1.000 poruka u testu reda, prekid, oporavak i gašenje. |
| run_monitored_stress (7 stavki) | 7/7 PASS; 120.000 benchmark poruka i 1.000 poruka dinamičkog reda, kompletan monitoring i gašenje. |

Namerni prekid veze tokom ASYNC serije: 3 zahteva potvrđena, 997 očekivano neuspešnih, bez nerešenih zahteva. Nakon oporavka proverena je isporuka po 100 poruka u oba smera. To je očekivana obrada greške, a ne gubitak pri redovnom radu.

U regresionim proverama nepotpuni PONG istekao je posle 15,00 s. Dodatna serverska provera integrisane verzije zabeležila je PEER_DOWN posle 14,99 s i PEER_UP nakon reconnect-a. Vrednosti oko 5 s i 15 s uključuju rezoluciju merenja i raspoređivanje niti. Izvor ovih vremena su evidentirani konzolni izlazi regresionih testova.

# 4.2. Stress test 1 — propusnost i kašnjenje

Release x64, lokalna TCP komunikacija; 4 scenarija (64 B i 65.536 B, SYNC/ASYNC), 3 ponavljanja po 10.000 poruka. Svih 120.000 potvrđeno je i sadržaj verifikovan. Prikazane su aritmetičke sredine tri serije; min–max je raspon, ne interval poverenja.

| Payload / režim | MiB/s (srednje) | Poziv (ms) | Potvrda (ms) |
| --- | --- | --- | --- |
| 64 B / SYNC | 0,252328 | 0,241777 | 0,241777 |
| 64 B / ASYNC | 0,185720 | 0,001268 | 1.070,393 |
| 65.536 B / SYNC | 138,100 | 0,449445 | 0,449445 |
| 65.536 B / ASYNC | 97,342233 | 0,038428 | 168,238 |

![Slika 8. Propusnost po režimu i veličini poruke.](grafikoni/01_propusnost.png)

![Slika 9. Razlika vremena povratka poziva i konačne potvrde.](grafikoni/02_kasnjenje.png)

ASYNC poziv je približno 191× kraći za 64 B i 11,7× za 65.536 B, ali potvrda stiže kasnije zbog čekanja u redu. U ovom eksperimentu SYNC je imao višu krajnju propusnost. Povratak poziva ne treba poistovetiti sa isporukom. Izvor: tabele/benchmark_sazetak.csv i benchmark_12_ponavljanja.csv.

Jedan mogući uzrok niže ASYNC propusnosti je način čekanja u AsyncSender.cpp: pri 64 zahteva u letu TAsyncSend čeka do 10 ms na stop događaj, dok CompleteAsync evidentira završetak, ali ne budi direktno tu nit. Periodično proveravanje zato može odložiti slanje naredne poruke, naročito pri malom payload-u. Bez zasebnog eksperimenta ne može se izdvojiti tačan doprinos ovog čekanja.

# 4.3. Stress test 2 — dinamički kružni red

U zasebnom testu opterećenja primalac je namerno usporen (delay 5 ms), a pošiljalac asinhrono predaje 1.000 poruka od 64 B. Time se stvara zaostatak koji opterećuje red. Posle obrade, svih 1.000 poruka je potvrđeno i verifikovano, a red je prazan.

![Slika 10. Rast i smanjivanje kapaciteta po događajima promene.](grafikoni/03_kruzni_red.png)

| Pokazatelj | Izmereno |
| --- | --- |
| Početni / maksimalni / završni kapacitet | 16 / 1.024 / 16 |
| Broj povećanja / smanjenja | 6 / 6 |
| Završna popunjenost | 0 |
| Potvrđeno i verifikovano | 1.000 / 1.000 |
| Propusnost ove serije | 0,0038078 MiB/s |

Kapacitet: 16 → 32 → 64 → 128 → 256 → 512 → 1.024 → 512 → 256 → 128 → 64 → 32 → 16. Grafikon prikazuje redosled događaja, ne ravnomernu vremensku osu, jer je rast evidentiran tokom prvog milisekundskog intervala. Rezultati potvrđuju očekivano udvostručavanje i vraćanje kapaciteta posle obrade. Izvor: tabele/stress_queue_resize_events.csv.

# 4.4. Monitoring — CPU

Monitoring je izvršen istovremeno sa oba stress testa. Konfiguracija predviđa 120 uzoraka; dobijeno je svih 120, u stvarnom rasponu 145,45 s. Za četiri procesa dostupno je 480/480 procesnih snimaka. Svih 10.152 upisa u counters.csv ima status 0. Uzorkovanje je sistemsko i procesno; CPU pojedinačnih procesa normalizovan je brojem 12 logičkih procesora.

![Slika 11. CPU procesa i sistema, sa fazama testiranja.](grafikoni/04_cpu.png)

| Faza | Potpuni intervali |
| --- | --- |
| SYNC 64 B | 5/5 |
| ASYNC 64 B | 7/7 |
| SYNC 65.536 B | 10/10 |
| ASYNC 65.536 B | 15/15 |
| Dinamički red | 12/12 |
| Ukupno | 49/49 |

Najveći zbirni uzorak CPU-a za četiri procesa unutar kompletnih intervala iznosi 20,10% (ASYNC 64 KiB); najveći sistemski uzorak je 63,50%. Sistemski brojač obuhvata i ostale procese, zato se ne pripisuje samo projektu. Sažetak svih faza nalazi se u tabele/resursi_po_fazi.csv.

# 4.5. Monitoring — memorija

Posmatrani su Private Bytes i Working Set. Private Bytes prikazuje privatnu komitovanu memoriju procesa, a Working Set trenutno rezidentnu memoriju, koja uključuje i deljene stranice. Njihove promene mogu nastati zbog alokatora, niti, TCP-a ili privremenog opterećenja, pa se ne tumače same kao dokaz curenja.

![Slika 12. Privatna i rezidentna memorija četiri procesa.](grafikoni/05_memorija.png)

Klijent A beleži maksimalno 20,62 MiB Private Bytes pri ASYNC porukama od 64 KiB. Posle opterećenja pada na 1,62 MiB, u odnosu na početnih 1,40 MiB. To je u skladu sa privremenim rastom reda i memorije za zahteve u letu. Nema tvrdnje o nepostojanju curenja samo na osnovu ovog pada; završna instrumentisana UMDH provera je odvojena.

# 4.6. Monitoring — niti i handle-ovi

![Slika 13. Broj niti i handle-ova za R1, R2, A i B.](grafikoni/06_niti_i_handle.png)

| Proces | Handle početak | Handle kraj | Maksimum |
| --- | --- | --- | --- |
| R1 | 73 | 73 | 74 |
| R2 | 75 | 75 | 76 |
| A | 67 | 69 | 70 |
| B | 67 | 67 | 67 |

Najviše 27 niti je istovremeno posmatrano u fazama; na kraju je zbir 15. Dodatna dva handle-a klijenta A na kraju monitoringa sama po sebi nisu dokaz curenja. Procesi se potom normalno završavaju. Stabilnost se dodatno proverava cikličnim testom i UMDH merenjem (odeljak 4.9).

# 4.7. Monitoring — promene konteksta

Context Switches/sec meri učestalost prebacivanja izvršavanja između niti. Za svaku procesnu ulogu sabrane su validne stope svih niti pripadajućeg PID-a; sistemski brojač prikazan je zasebno. Mapiranje koristi identifikator procesa i punu instancu brojača.

![Slika 14. Stope promena konteksta po procesu i sistemski zbir.](grafikoni/07_context_switches.png)

Najveća sistemska stopa iznosi 77.255/s. U punim intervalima SYNC 64 B prosečno je oko 72.984/s na nivou sistema, dok zbir četiri projektna procesa iznosi oko 36.772/s. Rezultat odgovara velikom broju malih sinhronih poruka i čestim čekanjima na potvrdu; sistemski zbir uključuje i druge procese.

Intervali koji prelaze granice faza ne pripisuju se pojedinačnoj fazi. Prazan deo nakon zadnjeg stress opterećenja predstavlja čekanje pre gašenja, ne nastavak slanja.

# 4.8. Monitoring — mrežno opterećenje

![Slika 15. TCPv4 segmenti/s i brojači mrežnog adaptera.](grafikoni/08_mreza.png)

Najveća sistemska stopa TCPv4 segmenata iznosi 157.915/s tokom SYNC 64 B. Ovaj brojač nije ograničen na replikaciju niti sam po sebi daje broj korisničkih bajtova.

Testovi su izvedeni na loopback adresi 127.0.0.1, pa saobraćaj aplikacije ne prolazi nužno kroz fizički Wi-Fi adapter. Brojač Wi-Fi bajtova/s prikazuje fizički mrežni interfejs, ne lokalnu propusnost replikacije. Zato je za stvarnu korisničku propusnost merodavan količnik potvrđenog payload-a i trajanja benchmark serije (odeljak 4.2). TCP sistemski brojači dopunjuju, ali ne zamenjuju taj pokazatelj.

# 4.9. UMDH, ciklusi i uredno gašenje

Na odvojenom instrumentisanom Debug x64 build-u korišćeni su UMDH i UST, sa klasičnim heap-om za testni klijent i PDB simbolima. Snimljena su četiri procesa nakon zagrevanja (po 100 poruka u četiri serije), zatim posle svakog od tri kruga sa po 4.000 poruka (SYNC 64 B i ASYNC 4.096 B u oba smera). Ukupno 12.000 merenih poruka i 400 za zagrevanje potvrđene su i primljene; redovi su prazni na kraju svakog kruga.

| Proces | Heap B posle warm | Broj blokova | Δ heap B (1/2/3) | Handle / niti |
| --- | --- | --- | --- | --- |
| R1 | 129.963 | 248 | 0 / 0 / 0 | 73 / 7 |
| R2 | 134.321 | 256 | 0 / 0 / 0 | 75 / 8 |
| A | 133.271 | 239 | 0 / 0 / 0 | 69 / 6 |
| B | 135.494 | 248 | 0 / 0 / 0 | 69 / 6 |

Svih 12 poređenja, za četiri uloge i tri kruga, ima 0 B razlike i u traženim alokacijama i u overhead-u. Svi evidentirani blokovi su praćeni stack trace-ovima. Broj handle-ova i niti ostaje isti od warm do round3. Private Bytes se može promeniti i kada su žive heap alokacije stabilne.

## Ciklični test lokalnog životnog ciklusa

| Uloga | Handle warm / kraj | Niti warm / kraj | Private Bytes warm / kraj |
| --- | --- | --- | --- |
| R1 | 69 / 69 | 6 / 6 | 1.003.520 / 1.044.480 |
| R2 | 71 / 71 | 7 / 7 | 1.060.864 / 1.097.728 |

Izvršeno je pet ciklusa po 50 registracija na svakom replikatoru (250 po replikatoru) uz duplex scenario. Broj niti i handle-ova se vraća na početne vrednosti. Uredno gašenje je potvrđeno i u klijentskoj i monitored-stress validaciji.

Zaključak merenja: u posmatranim scenarijima nije pronađen neto rast živih heap alokacija niti trajni rast handle-ova u ponovljenoj serverskoj validaciji. Rezultat je ograničen na testirane putanje i konkretno okruženje; nije matematički dokaz odsustva svih mogućih curenja. Sirovi UMDH snimci, diff fajlovi i CSV tabele priloženi su u validation/integrated-ca2ec8c-umdh/.

# 5. Zaključak

Realizovan je servis za replikaciju sa registracijom servisa, dvosmernim TCP prosleđivanjem i sinhronim i asinhronim režimom slanja. Klijentska biblioteka isporučuje primljene podatke callback funkciji; asinhroni režim odvaja predaju poruke od potvrde. Replikacija je ostvarena uz sopstvene strukture podataka, ograničenja memorije, kontrolu rokova i postupanje pri prekidu veze.

Završne funkcionalne i stress provere potvrđuju ponašanje u testiranim uslovima. Svih 121.000 poruka u nadziranom stress testu je potvrđeno i verifikovano. Red raste i smanjuje se prema očekivanju, monitoring obuhvata sve zahtevane metrike, a konačni UMDH test ima nultu neto razliku u svih 12 poređenja. Nije ustanovljen trajni rast handle-ova u cikličnom testu.

# 6. Potencijalna unapređenja

• Testiranje na dve fizičke mašine uz variranje mrežne latencije, gubitka veze i propusnosti, radi odvajanja ponašanja lokalnog TCP-a od stvarne mreže.

• Opciona šifrovana i autentifikovana peer komunikacija, kontrola pristupa po servisima i konfigurisanje parametara bez rekompilacije.

• Trajni red i opcioni kontrolisani retry uz idempotentne identifikatore, kako bi se izbegle duple isporuke posle prekida. To bi promenilo sadašnju semantiku eksplicitnog prijavljivanja greške.

• Produženi soak testovi i veći broj klijenata; buđenje ASYNC radne niti događajem pri završetku zahteva i direktno mapiranje servisa na ClientContext uz očuvanje referenci i sinhronizacije.

## Izvori i prateći materijal

Specifikacija IKP · Projektni zadaci 2026/27, projekat 20; Konačni dizajn i osnova za implementaciju (Tim20_KONACNI_DIZAJN_za_implementaciju.pdf); izvorni kod IKP-Tim20 (ca2ec8c); završni CSV/log rezultati klijentske, monitored-stress, UMDH i ciklične serverske validacije. Grafici i tabelarni sažeci izvedeni su iz priloženih merenja. Uputstvo za pokretanje i ponavljanje nalazi se u README.md, a detaljni podaci u docs/final-ca2ec8c/.

