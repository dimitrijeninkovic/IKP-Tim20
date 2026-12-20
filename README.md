# IKP-Tim20 — Sinhrona i asinhrona replikacija

Industrijski komunikacioni protokoli, projekat 20, 2026/27.  
Dimitrije Ninković (PR84/2023), Mladen Kovačević (PR85/2023).

Dva međusobno povezana TCP replikatora prosleđuju poruke između lokalnih procesa sa istim ID-jem servisa. Implementacija: C++, Windows, WinSock2. Python i PowerShell služe za testove i merenja.

- [Završna dokumentacija (PDF)](docs/final-ca2ec8c/IKP_Tim20_Finalna_Dokumentacija.pdf)
- [Grafikoni, tabele, sirova merenja i UMDH](docs/final-ca2ec8c/)
- Referentna implementacija: `ca2ec8c5b05ccb5a85dedbfcbd157f424c291a3c`. Rezultati su opisani sa ograničenjima u dokumentaciji.

## Izgradnja

Windows, Visual Studio 2026 (MSVC v145), C++ Desktop development i Windows SDK. Otvoriti `IKP-Tim20.slnx` i izabrati Release x64 ili iz Developer PowerShell-a u korenu repozitorijuma pokrenuti:

```powershell
msbuild .\IKP-Tim20.slnx /t:Rebuild /p:Configuration=Release /p:Platform=x64 /m
```

## Ručna demonstracija

Iz korena repozitorijuma otvoriti četiri zasebne konzole:

```powershell
Start-Process ".\x64\Release\Replikator.exe" -ArgumentList "5001","listen"
Start-Process ".\x64\Release\Replikator.exe" -ArgumentList "5002","connect","127.0.0.1"
```

Sačekati uspostavljanje peer veze (TCP 6001).

```powershell
Start-Process ".\x64\Release\Proces.exe" -ArgumentList "5001","5"
Start-Process ".\x64\Release\Proces.exe" -ArgumentList "5002","5"
```

U Proces A uneti `sync Zdravo`, zatim `async Asinhrona poruka`. U Proces B se prikazuje primljeni sadržaj; pošiljalac prikazuje potvrdu ili grešku. Probati obrnuti smer. Moguće je pokrenuti dodatni par sa ID-jem 8. Za kraj uneti `exit` u procesima, zatim Q u oba replikatora.

## Klijentska biblioteka

Postaviti callback funkcije pre povezivanja: `SetReceiveCallback` i `SetAsyncResultCallback`. Pozvati `ClientLibConnect`, `RegisterService` i `SendData` (MODE_SYNC = 1, MODE_ASYNC = 2). U SYNC režimu povratna vrednost označava konačni rezultat ili grešku; u ASYNC režimu `CLIENT_OK_QUEUED` označava prihvatanje u red, a konačni rezultat stiže preko callback-a. Podaci prijemnog callback-a važe tokom njegovog poziva. Callback treba brzo da se završi, bez čekanja na SYNC odgovor ili gašenja biblioteke. `ClientLibDisconnect` pozvati iz aplikacione niti.

## Testiranje

Pre automatizovanih provera ugasiti ručno pokrenute procese. Python 3.9.13 je korišćen u testiranju. Za serversku analizu resursa instalirati psutil:

```powershell
python -m pip install psutil
msbuild .\IKP-Tim20.slnx /t:Rebuild /p:Configuration=Debug /p:Platform=x64 /m
.\x64\Debug\DataStructureTests.exe
.\x64\Debug\HashMapTests.exe
.\x64\Debug\PendingTableTests.exe
.\x64\Debug\TcpProtocolTests.exe
python -B .\tests\registration_test.py
python -B .\tests\peer_test.py
python -B .\tests\peer_state_test.py
python -B .\tests\forwarding_test.py
python -B .\tests\lifecycle_test.py ".\measurements\lifecycle-$(Get-Date -Format yyyyMMdd-HHmmss)"
```

Za završnu klijentsku proveru i stress test, posle Release x64 build-a:

```powershell
python -B .\tests\proces_demo_test.py --configuration Release
python -B .\tests\sync_timeout_test.py
python -B .\tests\run_client_validation.py --configuration Release
python -B .\tests\run_monitored_stress.py --configuration Release --count 10000 --repeats 3 --seconds 120
```

`sync_timeout_test.py` je prethodno izvršen posle Release build-a. Monitored stress automatski pokreće oba testa i prati resurse tokom opterećenja. Lokalni izlazi se zapisuju u `measurements/`.

## UMDH

Potrebni su Debugging Tools for Windows x64 (proverena verzija SDK 19041), PDB simboli i administrator za privremeno UST podešavanje. Koristi se odvojen Debug build na klasičnom heap-u za instrumentisani test:

```powershell
$targets = (Resolve-Path .\tests\umdh.targets).Path
$out = Join-Path (Resolve-Path .\x64).Path 'Umdh\'
msbuild .\IKP-Tim20.slnx /t:Rebuild /p:Configuration=Debug /p:Platform=x64 "/p:ForceImportAfterCppTargets=$targets" "/p:OutDir=$out"
$tools = 'C:\IKP-Debuggers-19041\Windows Kits\10\Debuggers\x64'
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\tests\run_umdh.ps1 -Tools $tools -OutputDir ".\measurements\umdh-$(Get-Date -Format yyyyMMdd-HHmmss)"
```

Prilagoditi putanju do `umdh.exe` i `gflags.exe` lokalnoj instalaciji. Lokalni skript koristi privremeno UST podešavanje i vraća ga po završetku. Rezultati integrisanog merenja nakon zagrevanja i tri kruga: 12/12 poređenja sa 0 B neto rasta živih heap alokacija. Za pojedinosti pogledati dokumentaciju i priložene originalne rezultate.
