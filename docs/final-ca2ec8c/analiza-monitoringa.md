# IKP Tim 20 — analiza finalnih merenja

**Datum:** 20.12.2026. | **Konfiguracija:** Release x64, Windows, 12 logičkih procesora  
**Izvor:** IKP_Finalna_Merenja.zip — monitored-stress-20261220-183212-480645 i client-validation-20261220-182954-055506. Test se odnosi na verziju posle heartbeat ispravke (ca2ec8c, prema toku rada; identifikator commita nije upisan u CSV).

## 1. Funkcionalna validacija

Svih 10 klijentskih integracionih testova i svih sedam stavki monitored-stress validacije označeno je PASS. U 12 benchmark serija (četiri scenarija × tri ponavljanja × 10.000 poruka) potvrđeno je i verifikovano svih 120.000 poruka. U zasebnom testu kružnog reda verifikovano je još 1.000 poruka, ukupno 121.000 u monitored-stress seriji; nema neuspelih niti odbijenih poruka u tim serijama. Odvojeni test namernog prekida veze očekivano prijavljuje 3 potvrđene i 997 neuspelih poruka bez zahteva koji ostaju na čekanju; to nije neuspeh testa.

## 2. Propusnost i kašnjenje

Srednje vrednosti dobijene aritmetičkom sredinom 3 ponavljanja; min i max su raspon tri merenja, ne interval poverenja.

| Veličina | Režim | Propusnost (MiB/s), srednja | Min–max (MiB/s) | Srednje vreme poziva (ms) | Srednje vreme potvrde (ms) |
|---|---|---:|---:|---:|---:|
| 64 B | SYNC | 0,252328 | 0,240825–0,264683 | 0,241777 | 0,241777 |
| 64 B | ASYNC | 0,185720 | 0,176683–0,193757 | 0,001268 | 1.070,393333 |
| 65.536 B | SYNC | 138,100000 | 130,159–148,804 | 0,449445 | 0,449445 |
| 65.536 B | ASYNC | 97,342233 | 79,5607–110,376 | 0,038428 | 168,238000 |

ASYNC se vraća posle prihvatanja u red, a potvrda nastaje kasnije. Srednje vreme poziva ASYNC je oko 191 puta kraće za 64 B i 11,7 puta kraće za 65.536 B od SYNC vremena poziva. To nije tvrdnja da ASYNC povećava krajnju propusnost: u ovim merenjima SYNC ima višu propusnost. U ASYNC serijama su evidentirani ponovljeni pozivi zbog punog reda (369 za 64 B i 1.196 za 65.536 B), ali je nakon obrade svih 10.000 poruka po seriji potvrđeno. Poziv i potvrda nisu ista metrika. P95 u CSV sažetku je srednja vrednost P95 po pojedinačnim serijama, nije P95 svih objedinjeno posmatranih uzoraka. Najveće vreme potvrde je najveća vrednost iz tri serije.

## 3. Dinamički kružni red

Kapacitet 16 → 32 → 64 → 128 → 256 → 512 → 1.024 → 512 → 256 → 128 → 64 → 32 → 16. Šest događaja GROW i šest SHRINK, završna popunjenost 0, potvrđeno 1.000/1.000 poruka. Rast se desio tokom prvog zabeleženog milisekundskog intervala (timestamp_ms = 0); grafikon zato prikazuje redosled događaja, ne ravnomernu vremensku osu. Vrednosti popunjenosti predstavljaju samo stanje pri događajima promene kapaciteta.

## 4. Monitoring

120/120 snimaka; od prvog do poslednjeg prošlo je 145,45 s prema stvarnim timestampovima (brojač --seconds 120 označava broj planiranih uzoraka, a ne garantovano tačno trajanje). Svih 480 procesnih snimaka i procena stopa niti kompletno; svih 10.152 upisa u counters.csv imaju status 0. Pokrivenost tokom pet faza je 5/5, 7/7, 10/10, 15/15 i 12/12; ukupno 49/49 potpunih intervala. Između uzoraka na granicama faza ne pripisujemo stope pojedinačnoj fazi.

- CPU: zbir CPU vremena pojedinačnih procesa normalizovan je brojem logičkih procesora (12). Sistemski CPU prikazan odvojeno, uključuje i ostale procese. Najveća zbirna uzorkovana vrednost za četiri procesa unutar punih intervala je 20,10% tokom ASYNC 64 KiB. Najveći sistemski uzorak je 63,50%.
- Memorija: najveći Private Bytes po procesu je 20,62 MiB kod klijenta A (ASYNC 64 KiB), uz pad na 1,62 MiB u poslednjem snimku, početno 1,40 MiB. Ovaj pad je u skladu sa privremenim opterećenjem reda; sam po sebi nije dokaz nepostojanja curenja. Odvojena završna UMDH analiza ostaje potrebna. Working Set je rezidentna memorija; ne predstavlja samo privatne alokacije.
- Niti: najviše 27 istovremeno posmatranih niti (zbir u fazama), na kraju 15. R1/R2 su replikatori, A/B su klijenti. Mapiranje koristi punu instancu brojača i PID, ne naziv instance bez sufiksa.
- Handle-ovi: početak/kraj R1 73/73, R2 75/75, A 67/69, B 67/67. Maksimalni brojevi po procesu 74, 76, 70 i 67. Dva dodatna handle-a klijenta A na kraju sama po sebi nisu dokaz curenja, niti možemo iz ovog testa zaključiti da curenja nema. Procesi se potom uredno završavaju.
- Context switches: zbir validnih stopa po svim nitima za svaki PID; sistemski brojač prikazan odvojeno. Vrh ukupnog sistemskog brojača je 77.255/s, a prosečno u punim intervalima SYNC 64 B oko 72.984/s (sistem) i 36.772/s (zbir četiri procesa).
- TCP: najveća sistemska stopa je 157.915 segmenata/s u SYNC 64 B. Testovi su lokalni preko loopback adrese 127.0.0.1; Wi-Fi brojač meri fizički adapter i ne predstavlja propusnost ove replikacije. Koristiti aplikativnu propusnost iz benchmark CSV-a i sistemske TCPv4 segmente/s kao različite dopunske pokazatelje.

Grafikoni vremenskih serija koriste vreme od prvog uzorka i obojene faze prema UTC timestampovima iz phase_intervals.csv. Prazan deo nakon poslednje faze predstavlja vreme čekanja pre urednog gašenja, ne nastavljanje stress opterećenja.

## 5. Šta koristiti u završnoj dokumentaciji

1. Propusnost i kašnjenje, zajedno sa objašnjenjem razlike poziv–potvrda.
2. Grafikon dinamičkog kružnog reda za drugi stress test.
3. Grafikone CPU, memorija, niti/handle-ovi, context switches i TCP kao dokaz monitoringa.
4. Tabele sa rezultatima i pokrivenošću. Sačuvati originalni ZIP kao dokaz.
5. Dopuniti odvojenim završnim UMDH rezultatima i datumom/commitom konačnog testiranja, ako se implementacija ponovo promeni.

**Ograničenja interpretacije:** tri ponavljanja po scenariju, jedna lokalna mašina, lokalna TCP veza, bez tvrdnje o fizičkoj mreži ili univerzalnim performansama. Ovaj paket nije finalna dokumentacija projekta, već materijal za poglavlje Rezultati testiranja. Podaci o UMDH nisu deo dostavljenog ZIP-a.

---

**Dopuna za konačnu dokumentaciju:** odvojeni serverski UMDH i ciklični rezultati naknadno su dostavljeni za ca2ec8c. Nalaze se u `validation/integrated-ca2ec8c-umdh/` i `validation/integrated-ca2ec8c-cycles/`. Dvanaest UMDH poređenja sa 0 B rasta obrađeno je u konačnoj dokumentaciji, odeljak 4.9.
