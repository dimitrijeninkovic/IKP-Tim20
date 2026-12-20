# Tim 20 – serverski deo replikacije

Osnova provere je commit `c113ead` sa grane `feature/replication-benchmarks`. Provere su izvedene na Windows-u, Debug x64, preko TCP loopback veze.

## Put poruke

Proces A → R1 → R2 → proces B → R2 → R1 → proces A.

1. R1 sluša lokalne procese na izabranom portu (npr. 5001), a R2 na drugom (5002). Nit `TAccept` otvara po jednu `TClientHandler` nit za svaki prihvaćeni soket.
2. `REGISTER` povezuje pozitivan `serviceId` sa soketom. Hash mapa počinje sa 16 korpi, kolizije rešava ulančavanjem i udvostručuje kapacitet iznad 75% popunjenosti. Na istom replikatoru važi jedna registracija po vezi i po ID-ju. Pri odjavi ili prekidu proverava se vlasništvo pre uklanjanja.
3. Handler proverava da li pošiljalac poseduje prijavljeni ID. Za `DATA_SYNC` i `DATA_ASYNC` kreira izlazni zahtev i šalje podatke drugom replikatoru. Nastavlja prijem bez čekanja udaljenog ACK-a. Razlika između režima je na klijentu.
4. Drugi replikator pronalazi isti ID u svom registru, upisuje zahtev za lokalnu isporuku i šalje `DELIVER`. Ako usluga ne postoji, vraća status 8. Primalac po završetku callback-a vraća ACK sa ID-jem iz `DELIVER`.
5. `PendingTable` razlikuje smer, servis i broj zahteva. Pamti i prosleđeni broj, klijenta, sesiju, registraciju i rok. Za dati smer i servis prihvata samo jedinstven izvorni i prosleđeni broj. Pri ponovnom korišćenju broja replikator može dodeliti novi broj za sledeći korak. Na povratku se obnavlja prvobitni broj. Samo nit koja ukloni zapis može poslati završni rezultat. Zakasneli odgovori bez zapisa se ignorišu.

## Veza i sinhronizacija

R1 sluša na portu 6001. R2 inicira vezu i ponavlja pokušaj nakon 5 s. Nit `TPeerRecv` razmenjuje HELLO, zatim prati odgovore na heartbeat svakih 5 s. Bez validnog odgovora 15 s prekida sesiju. Zakasneli odgovor važi jednom za aktivan ping. Generacija sesije sprečava slanje odgovora starog zahteva preko nove veze. Soket u toku HELLO rukovanja se posebno evidentira da gašenje može odmah prekinuti parcijalno primljenu poruku, pre objave aktivne sesije. Obe postavke soket timeout-a proveravaju se pre rukovanja.

Posle ACK-a za registraciju sledi trenutno stanje veze. Pri promeni stanja registrovani klijenti dobijaju `PEER_DOWN` (11, status 7) ili `PEER_UP` (12, status 0). Oba nose lokalni ID, requestId 0 i prazan sadržaj. Replikator ne ponavlja stare zahteve pri reconnect-u.

`registryLock` štiti mapu, listu registracija, sesiju i pending tabelu. Nit izdvaja zapise i zadržava referencu na klijenta pre otključavanja. Slanje se obavlja izvan te brave, pod zasebnom bravom za ceo okvir po soketu. Svaka registracija ima generaciju. Neposredno pre slanja `DELIVER` ili završnog rezultata server proverava da pripada istoj generaciji, pa odgovor iz stare registracije ne može da ode preko ponovo registrovanog soketa. Nit `TAccept` je jedini vlasnik liste prihvaćenih veza. Pri gašenju se prvo prekidaju svi klijentski soketi, zatim se čekaju niti i zatvaraju handle-ovi. Glavna nit proverava rokove približno svakih 50 ms. Rok zahteva je 5 s (status 6). Gubitak peer veze završava lokalne zahteve statusom 7, a nestanak primaoca vraća status 9.

## Provere i rezultati

Debug x64 je izgrađen bez upozorenja i grešaka. Prošli su HashMapTests, TcpProtocolTests, DataStructureTests i sve četiri postojeće Python provere (registration, peer, peer_state, forwarding). Pokriveni su odbijanje duplikata, nepostojeći servis, zakasneli odgovori, timeout, nestanak peer veze, heartbeat i reconnect.

Nova samostalna grupa `PendingTableTests` proverava ključeve po smeru i servisu, kolizije u hash korpi, duple izvorne i prosleđene ID-jeve, isteke, selektivno čišćenje, ponovnu upotrebu ID-ja i obradu 10.000 zahteva. `peer_test.py` dodatno prekida server dok peer šalje HELLO u delovima. `forwarding_test.py` koristi isti soket i isti ID pre i posle odjave uz zahteve u oba smera.

Na lokalno objedinjenoj verziji feature/final-integration sa ovim izmenama Debug x64 build je prošao sa 0 upozorenja i 0 grešaka. run_client_validation.py --configuration Debug --count 10000 prošao je svih 10 scenarija. Četiri batch testa su potvrdila po 10.000 poruka za SYNC/ASYNC i payload-e od 64 B/65.536 B. Testovi su obuhvatili granice API-ja, proširenje reda sa 16 na 1.024 i povratak na 16, prekid sa 997 otkazanih poruka i nulom preostalih zahteva, ponovnu vezu i uredno gašenje. Sva četiri zasebna C++ testa i četiri Python integraciona testa prošla su na istoj verziji.

### Registracije i gašenje

U [merenju životnog ciklusa](validation/cycles.csv) svaki replikator je posle zagrevanja obradio 5 serija po 50 povezivanja, registracija, odjava i zatvaranja. Posle svakog kruga ostala je samo jedna uspostavljena TCP veza između replikatora. R1 je zadržao dva listener-a i R2 jedan.

| Proces | Handle-ovi pre / posle | Niti pre / posle | Privatni bajtovi pre / posle 250 ciklusa |
|---|---:|---:|---:|
| R1 | 69 / 69 | 6 / 6 | 1.011.712 / 1.052.672 |
| R2 | 71 / 71 | 7 / 7 | 1.040.384 / 1.077.248 |

U ovom ponovljenom merenju broj handle-ova i niti ostao je isti kroz zagrevanje, 250 ciklusa i dvosmerni saobraćaj. Posle 250 ciklusa privatni bajtovi su porasli za 40.960 B na R1 i 36.864 B na R2. UMDH poređenja posle pražnjenja reda pokazuju nula bajtova rasta živih heap alokacija.

Četiri para servisa sa ID-jevima 5, 8, 17 i 21 istovremeno su razmenila po 50 poruka u svakom smeru, ukupno 400. Test proverava ID, sadržaj, smer i broj potvrde. Nakon gašenja procesa primaoca tokom čekanja na ACK, pošiljalac je dobio status 9. Ponovna registracija i zahtev sa istim izvornim brojem su prošli. Pri urednom gašenju R2 sa po 20 zahteva u svakom smeru, preživeli pošiljalac je primio 20 grešaka i PEER_DOWN. Klijentski soketi su prijavili kraj toka. Oba procesa su izašla sa kodom 0.

### Redovan Debug x64

Posle 400 poruka za zagrevanje izvršena su tri kruga. Po krugu svaki klijent šalje 1.000 SYNC poruka od 64 B i 1.000 ASYNC od 4.096 B. [Svih 12.000 poruka](validation/batches.csv) je primljeno i potvrđeno bez greške sadržaja ili redosleda. Svih šest ASYNC serija dostiglo je kapacitet 1.024, zatim se vratilo na 16 sa nula stavki i nula bajtova u redu.

[Uzorci resursa](validation/resources.csv) uzeti su posle pražnjenja reda. Posle prvog punog kruga privatna memorija oba replikatora bila je ista kroz sva tri kruga (1.126.400 i 1.171.456 B). Kod klijenta A menjala se od 2.039.808 do 1.777.664 B, a kod B rasla od 1.761.280 preko 1.769.472 do 1.900.544 B. Broj handle-ova i niti bio je konstantan za sva četiri procesa. Privatna memorija uključuje i prostor koji alokator zadržava za ponovnu upotrebu. Sam rast tog broja ne dokazuje curenje.

### UMDH - rezultati za sva četiri procesa

UMDH 10.0.19041.685 (x64) je prikupio 16 snimaka uz uključen UST na objedinjenoj verziji posle ispravki. Za svaki od četiri procesa snimljeno je stanje nakon zagrevanja (400 poruka ukupno), zatim nakon svakog od tri kruga. PID svakog procesa ostao je isti. U [12 serija](validation/umdh/batches.csv) primljeno je i potvrđeno svih 6.000 SYNC i 6.000 ASYNC poruka. Smerovi su testirani naizmenično. Pre snimanja provereni su sadržaj, redosled, završetak zahteva i prazan red kapaciteta 16. Uzorci su uzeti nakon jedne sekunde mirovanja.

| Proces | PID | Blokovi u svakom snimku | Traženi bajtovi u svakom snimku | Razlika u odnosu na zagrevanje, krugovi 1 / 2 / 3 (B) | Handle-ovi / niti |
|---|---:|---:|---:|---:|---:|
| R1 | 28008 | 261 | 144.183 | 0 / 0 / 0 | 79 / 7 |
| R2 | 17928 | 256 | 134.321 | 0 / 0 / 0 | 75 / 8 |
| Klijent A | 18328 | 265 | 151.082 | 0 / 0 / 0 | 75 / 6 |
| Klijent B | 24128 | 244 | 134.190 | 0 / 0 / 0 | 69 / 6 |

Svih [12 UMDH poređenja](validation/umdh/diffs.csv) dalo je razliku 0 B i za traženu memoriju i za režiju alokatora. [Svi evidentirani blokovi](validation/umdh/heaps.csv) imali su trag steka. Za svaki PID podudarali su se i brojevi blokova po tragu, veličini i režiji. [Broj handle-ova, niti i TCP veza](validation/umdh/resources.csv) ostao je stabilan. Sva četiri procesa uredno su se ugasila. Po završetku je UST isključen za oba programa.

U ovom opterećenju nema uočenog rasta živih heap alokacija. Merenje obuhvata stanje nakon pražnjenja reda, pa ne pokazuje vršnu potrošnju tokom slanja. Za klijente je korišćen klasičan heap. Nalaz se zato ne može direktno preneti na SegmentHeap redovnog build-a. [Raniji probni snimci](validation/umdh-initial.csv) pripadaju drugim procesima i nisu uključeni u poređenja.

## Ponavljanje merenja

Pokrenuti iz korena repozitorijuma u Developer PowerShell-u za Visual Studio sa instaliranim x64 C++ alatima, Python-om i paketom `psutil` (provereno sa 7.2.2). Port 6001 mora biti slobodan. Pokrenuti testove redom. Izabrati nove direktorijume za svako merenje.

```powershell
msbuild IKP-Tim20.slnx /p:Configuration=Debug /p:Platform=x64
.\x64\Debug\HashMapTests.exe
.\x64\Debug\PendingTableTests.exe
.\x64\Debug\TcpProtocolTests.exe
.\x64\Debug\DataStructureTests.exe
python -B tests/registration_test.py
python -B tests/peer_test.py
python -B tests/peer_state_test.py
python -B tests/forwarding_test.py
python -B tests/run_client_validation.py --configuration Debug --count 10000
python -B tests/lifecycle_test.py validation-raw/cycles
python -B tests/heap_validation.py validation-raw/regular
```

Za UMDH koristiti x64 Debugging Tools iz Windows 10 SDK-a 19041. [Microsoft opisuje grešku Windows 11 SDK-a](https://learn.microsoft.com/en-us/troubleshoot/windows/win32/umdh-windows-11-sdk-not-work-fine) zbog koje se može prijaviti puna baza tragova. U ovoj proveri verzija 26100 nije prikupila tragove. Sa verzijom 19041 redovan ClientLibTests sa SegmentHeap nije dao upotrebljive tragove, pa za merenje koristimo zaseban izlaz i isključujemo SegmentHeap samo u manifestu test klijenta. Redovan build ostaje neizmenjen.

```powershell
$targets = (Resolve-Path tests/umdh.targets).Path
$out = Join-Path (Resolve-Path x64).Path 'Umdh\'
msbuild IKP-Tim20.slnx /p:Configuration=Debug /p:Platform=x64 "/p:ForceImportAfterCppTargets=$targets" "/p:OutDir=$out"
$tools = 'C:\Program Files (x86)\Windows Kits\10\Debuggers\x64'
pwsh -NoProfile -File tests/run_umdh.ps1 -Tools $tools -OutputDir validation-raw/heap
```

Putanja `$tools` treba da sadrži odgovarajući umdh.exe i gflags.exe. Pomoćna skripta uz UAC uključuje UST za Replikator.exe i ClientLibTests.exe, zatim po završetku ili posle pet minuta isključuje samo zastavice koje je sama uključila. Dok su zastavice aktivne, važe za svaki nov proces tog imena. Ako je pomoćna skripta prinudno prekinuta, proveriti `gflags /i` za oba imena. Test koristi lokalne PDB datoteke. Sirovi snimci i poređenja ostaju u poddirektorijumu `results` zadatog izlaza jer sadrže lokalne putanje i adrese procesa.
