# Testowanie biblioteki

`./runalltests.sh` uruchamia poniższe etapy na Linuksie. Błąd polecenia
zatrzymuje zestaw. `--stage NAME` uruchamia ten sam etap osobno. Buildy
i generowane corpusy trafiają do `.build/gate`; etap `clean` zastępuje
wyłącznie własną kopię źródeł.

| Etap | Kontrole |
| --- | --- |
| `host` | GCC Release/LTO, testy UTF-8/JSON/liczb/writera/literałów, kolejności bajtów/SHA-256, kontenerów, serwerów HTTP i WebSocket oraz gniazd, operacje systemu plików, C++17, niezależna kontrola najkrótszego zapisu, kompilowane literały i przykłady C/C++, odrzucanie błędnego ABI, przykładowe aplikacje C i C++ korzystające z zainstalowanego pakietu. |
| `sanitizers` | Clang ASan, UBSan i LeakSanitizer obejmujące bibliotekę i programy testowe. |
| `memcheck` | Valgrind uruchamia programy testowe, programy sprawdzające literały i przykłady. |
| `fuzz` | Osobne przebiegi libFuzzer z ustalonym seedem dla parsera/UTF-8, dokładnych liczb/literałów, operacji writera, żądań HTTP, wysyłanych plików i ramek WebSocket; każdy ma ograniczoną liczbę prób. |
| `freestanding` | Buduje archiwa profili z `scripts/freestanding.sh` i linkuje program kontrolny. Zapisuje rozmiary i użycie stosu, odrzuca symbole alokacji we własnych obiektach i kompletnym programie. Uruchamia próby odrzucania błędnego ABI kompilatorami i flagami każdego profilu, bo część błędów pakowania zmienia tylko układ 32-bitowy. |
| `comparison` | Przypięte porównanie coreJSON/yyjson z instrumentacją źródeł upstream i właściwego parsera. |
| `clean` | Pierwszy configure/build/test w kopii źródeł ze spacjami, bez stanu buildu, potem build przyrostowy; wszystko najstarszym obsługiwanym CMake (`third_party/cmake_minimum_version.conf`). Każde `cmake_minimum_required` musi deklarować tę wersję. |
| `analysis` | cppcheck w wersji z `third_party/cppcheck_version.conf` sprawdza przenośne moduły C i hostowe moduły C11/C++17. |
| `complexity` | Złożoność kognitywna z clang-tidy (`readability-function-cognitive-complexity`, próg 25 w `.clang-tidy`) i cyklomatyczna z Metrix++ przypiętego w `third_party/metrixpp_version.conf` (limit 15 w `tests/complexity.json`), dla `include`, `src` i `tools`. Etap pada, gdy funkcja nowo przekracza limit albo jest bardziej złożona, niż zapisuje `tests/complexity_baseline.tsv`. |
| `quality` | Składnia Bash, clang-format, whitespace źródeł, PMD CPD dla własnego kodu produkcyjnego, testów i przykładów oraz hooki Git sprawdzane w tymczasowym repozytorium (`tests/check_hooks.sh`). |

Lista odniesienia złożoności wymienia funkcje, które przekraczały limit przy
dodaniu etapu. Po zamierzonej zmianie zastąp ją plikiem
`.build/gate/complexity/report/complexity_baseline.tsv`; `report.txt` obok
niego podaje różnice. clang-tidy mierzy źródła tak, jak kompiluje je build
Linuksa, więc kod wewnątrz `#ifdef _WIN32` liczy tylko Metrix++.

Profile freestanding obejmują Cortex-M0+ (RP2040), M33 (RP2350 ARM, softfp),
M4 (STM32G474, hard-float), RP2350 RISC-V i ESP32-S3 (Xtensa). Każdy używa
flag maszynowych firmware swojej platformy.

Potrzebne narzędzia systemowe to CMake, Ninja, GCC/G++, Clang/Clang++ 18
z libFuzzer, Valgrind, arm-none-eabi GCC/G++ z newlib i libstdc++, binutils, Java, clang-format, clang-tidy z run-clang-tidy, Python 3, ripgrep,
curl, tar, Git, pakiet deweloperski OpenSSL oraz systemowe certyfikaty CA.
Unity, cppcheck, PMD, Metrix++, toolchainy RISC-V i Xtensa
oraz najstarszy obsługiwany CMake są przypięte w `third_party/*_version.conf`; `./scripts/ensure_tools.sh` instaluje je
w `.build/tools`, sprawdzając rewizje i sumy SHA-256. Bramka tylko sprawdza
ich obecność; `--tools-root` albo `JHBASE_TOOLS_ROOT` wskazuje inne miejsce.
Testy czytają istniejące oczekiwania liczbowe z HAL
`tests/fixtures/device_tree/cases.json`. Nie czytają firmware'u testów
sprzętowych. LeakSanitizer wymaga środowiska bez ograniczeń ptrace.
CTest zapisuje JUnit XML w każdym katalogu buildu hostowego. Zestaw
`vscode_workspace` (etykieta `tooling`) sprawdza dokumenty zadań VS Code
i uruchamia sterownik workspace na tymczasowej kopii drzewa; zobacz
[VS Code](vscode.md). `-DJHBASE_VSCODE_CHECK=OFF` pomija go w buildzie.

Testy zawierają niezależne wektory bajtów i składni, zdekodowane duplikaty
nazw, dokładne tokeny liczb, granice pojemności, niezmienność wyjść, głębokie
zagnieżdżenia i ponowne użycie scratch. Nie zależą od Pythona ani SDK.
Fuzzing sprawdza też zakresy tokenów, relacje rodziców/rodzeństwa i zdekodowane
UTF-8. Fuzzery HTTP podają każde żądanie w całości i w kawałkach, a potem
oczekują tej samej odpowiedzi, złożonej z jednej kompletnej wiadomości. Przy
wysyłaniu plików sprawdzają też ścieżkę i bajty, które trafiają do zapisu.
Fuzzer WebSocket podaje te same bajty dwukrotnie. Najpierw wysyła je jako
ramki po nawiązaniu połączenia, a potem jako żądanie Upgrade na nowym połączeniu.
Ograniczony przebieg jest smoke testem, nie dowodem pełnego pokrycia.

Przygotuj raz źródła porównania, a potem uruchom pełną bramkę Linuksa:

```sh
./runalltests.sh --prepare -j4
./runalltests.sh -j4
./runalltests.sh --list-stages
./runalltests.sh --stage host -j4
```

`--prepare --stage NAME` buduje natywny instalator z przypiętymi bibliotekami
libarchive, zlib i curl oraz przygotowuje narzędzia wybranego etapu. Runner
testów buduje weryfikator offline ze sprawdzanego checkoutu, odczytuje stan
narzędzi i podaje polecenie naprawy, jeśli któregoś brakuje lub zostało
zmienione. Narzędzia i źródła porównania
trafiają do `.build`. Biblioteki i dane zgodności Unicode trafiają do
ignorowanych katalogów źródeł i fixture. `JHBASE_COMPARISON_ROOT` wskazuje
cache porównania na etapie przygotowania i testów. Zobacz
[zależności](dependencies.md) i [wybór parsera](parser-choice.md).

`--commit [REF]` uruchamia runner wskazanego commita z czystego worktree na
odłączonym HEAD, a następnie usuwa to worktree. Domyślnie sprawdza HEAD,
a fixture liczb czyta z jawnie wskazanego checkoutu HAL. Lokalne
niezacommitowane zmiany są pomijane, także zmiany samego runnera:

```sh
./runalltests.sh --commit HEAD --hal-root /path/to/matching/HAL -j4
```

Każdy fuzzer używa obecnie `-runs=100000 -seed=8259 -max_len=4096 -timeout=3`.
Zbiory wejść i artefakty awarii mają osobne katalogi dla każdego programu.
Sanitizery i kontrola wycieków pozostają włączone. CPD odrzuca bloki duplikacji
od 100 tokenów w obu własnych zakresach; kod porównawczy upstream jest poza
tymi zakresami. Kod testów urządzeń pozostaje poza domyślnymi kontrolami.

Program sprawdzający literały korzysta z niezależnych oczekiwanych bitów fixture
HAL, a następnie kompiluje i uruchamia rzeczywiste wygenerowane literały jako
C11 i C++17. Odczyt liczb sprawdzają też ustalone wektory IEEE i bezpośrednie
odczyty natywne; najkrótszy zapis jest porównywany z C++17 `to_chars`/`from_chars`.
Kompletne przykłady są wyodrębniane z każdej wersji Markdown API i sprawdzane
jako C11 oraz C++17. Zmiana kodu uruchamia ponowne generowanie; obie wersje
językowe muszą mieć identyczne przykłady. Samodzielne przykłady liczb i writera
również działają w obu językach programowania.

Dla natywnego MSVC x64 i Win32 użyj [checklisty Windows](windows.md)
i `runalltests.ps1`. Runner uruchamia te same zestawy CTest, także sprawdzenie
układu i pakowania. Próby z flagą krótkich enumów dotyczą tylko GCC/Clang:
publiczny status musi zachować 32 bity z `-fshort-enums`, bez selektora.
Test przechwytujący alokacje przez linker GNU jest właściwy dla Linuksa.

Cross kompilacja i statyczne raporty `.su` nie potwierdzają czasu na urządzeniu,
maksymalnego stosu runtime ani rozmiaru zlinkowanego firmware. Te dane podają
[pomiary na urządzeniach](#pomiary-na-urządzeniach). Wynik Linuksa nie
potwierdza odbioru MSVC/Win32. Te testy nie uruchamiają produkcyjnych generatorów.

Bramka hosta sprawdza build z Unicode wyłączonym i włączonym. Sanitizery,
Valgrind, fuzzer JSON/UTF-8 i czysty build obejmują adapter NFC oraz właściwe
źródło utf8proc. Zestaw UTF-8 sprawdza niezależny przypięty
`NormalizationTest.txt` i regresję pomiaru z buforem NULL. Freestanding
linkuje każdy profil z NFC i bez niego, w obu szukając symboli alokacji.
Windows również sprawdza oba ustawienia modułu dla każdej architektury.

## GitHub Actions

Workflow sprawdza wszystkie commity przekazane w zdarzeniu push na gałąź,
także gdy push zawiera kilka commitów. Dla pull requestów testuje commit
scalenia przygotowany przez GitHub. Można go też uruchomić ręcznie. Push
ponad limit matrycy GitHub wynoszący 256 commitów kończy się jawnym błędem.

Ubuntu 24.04 uruchamia każdy etap z `runalltests.sh --list-stages`. Windows
Server 2022 uruchamia `runalltests.ps1` dla MSVC x64 i Win32, każdą architekturę
z Unicode i bez niego. Joby korzystają z przypiętego fixture liczb HAL
i nie wymagają sprzętu. Kontrola **CI passed** wymaga zaliczenia całej macierzy.
Raporty testów i dane wejściowe ewentualnych awarii fuzzerów są w artefaktach
przebiegu. [Workflow](../../.github/workflows/ci.yml)

## Testy enumeracji portów szeregowych

Na Linuksie `test_serial` buduje tymczasowy katalog `/dev` i drzewo sysfs.
Sprawdza porty CDC, mostki USB-UART, porty PNP i AMBA, ukrywanie portów
platformowych, dowiązania w `/dev`, regułę położenia dla urządzeń z kilkoma
interfejsami, sposób, w jaki pyserial czyta pierwszą linię i usuwa białe
znaki, oraz porty, dla których pyserial zgłasza wyjątek. Osobny przypadek
porównuje rozwiązywanie ścieżek z `os.path.realpath` z Pythona, także dla
wiszących i zapętlonych dowiązań. Na każdym hoście test sprawdza też parsery
identyfikatorów urządzeń i ścieżek położenia z Windows, szukanie numeru
seryjnego USB u rodzica oraz ciągi `usb_info` i `usb_description`. Test
zainstalowanego pakietu linkuje publiczną funkcję z C i C++. Przy próbie
sprzętowej porównaj każde pole każdego portu z
`serial.tools.list_ports.comports()`.

## Testy plików hosta

Z `JHBASE_HOST=ON` buildy natywne, sanitizery i Windows sprawdzają też API plików
hosta: limity odczytu binarnego, ścieżki UTF-8, tryb sprawdzania, sprzątanie plików
tymczasowych i błędy alokacji na granicy API C. Testy natywne i sanitizery stosują
wspólny licznik awarii dla globalnego `operator new` i testowej implementacji
`jb_heap_allocator`. Dzięki temu kontrola błędów pozostaje aktywna po przeniesieniu
operacji z kontenerów C++ do C. Symbol alokatora dostarcza program testowy;
kod produkcyjny nie ma przełącznika wymuszania awarii. Program hosta dla Valgrinda
korzysta z produkcyjnego alokatora bez tych podmian, tak jak przykłady
kontenerów. Test filesystemu dostarcza własny alokator do sprawdzania awarii
alokacji i liczby niezwróconych bloków.

Runner zapisuje osobny raport Valgrinda dla każdego PID w teście hosta.
Proces główny przechodzi pełną kontrolę wycieków. Potomek kończący się
przed `exec` może zachować odwołania do pamięci odziedziczonej po rodzicu.
Runner pomija raport potomka zawierający wyłącznie `still reachable`.
Pozostałe zgłoszenia potomków wypisuje i zatrzymuje etap.

Regresje filesystemu obejmują junction z końcową kropką/spacją, pliki read-only,
zmianę wielkości liter nazwy i hardlinki na Windows. Linux sprawdza podmianę
katalogu na link tuż przed otwarciem, dzieci spoza UTF-8 i przejście poza
PATH_MAX. Testy mapy ograniczają liczbę porównań wyszukiwania po uporządkowanym
wstawianiu i usuwaniu, więc wykrywają wyłączenie balansowania AVL.

Kontrole instalacji kompilują i linkują aplikacje C oraz C++ korzystające
z `jb::host`, a także osobną aplikację C linkowaną wyłącznie z `jb::filesystem`.
Ta ostatnia pobiera cwd przez API C i zapisuje je do stringa po ustawieniu rozmiaru.
Profile freestanding nadal kompilują wyłącznie źródła przenośne.

Ten sam program testuje cytowanie argumentów procesów, puste argumenty,
środowisko UTF-8 i cwd, jednoczesny binarny stdout/stderr, równoległe wywołania,
błędy uruchomienia, anulowanie, timeout i błędy callbacka wyjścia. Potomek
utrzymuje otwarte potoki i próbuje opóźnionego zapisu: zakończenie musi
uniemożliwić zapis, także po normalnym wyjściu procesu głównego. Linux sprawdza
też zakończenie sygnałem i uruchamianie z zamkniętymi standardowymi deskryptorami.
Przypadki anulowania odwzorowują `cmake --build` z ninja: proces główny ginie od
SIGINT, inny proces jego grupy zatrzymuje potomka we własnej grupie procesów,
a drzewo ignorujące SIGINT ginie, gdy timeout skróci okres oczekiwania.
Scenariusze należą do istniejących konfiguracji hosta, sanitizerów, memcheck i Windows.

## Testy gniazd

`test_socket` i `test_http_loopback` używają prawdziwych gniazd pętli zwrotnej
i nie łączą się z innym komputerem. Przypadki IPv6 wymagają adresu `::1`;
w systemie bez niego są zgłaszane jako pominięte. Na Linuksie `test_socket`
wstrzymuje też połączenia i podstawia błędy wywołań systemu przez `--wrap`.

`test_http_loopback` uruchamia serwer HTTP na porcie. Sprawdza żądanie
nadchodzące po jednym bajcie, powolne odbieranie odpowiedzi, klientów znikających
w trakcie żądania i odpowiedzi, więcej klientów niż miejsc, zajęty port, ponowny
start na tym samym porcie i każdy limit czasu. Test przesuwa zegar serwera, więc
na te limity nie czeka.

## Testy archiwów

Z `JHBASE_ARCHIVE=ON` program `test_archive` tworzy swoje archiwa writerem
libarchive, także z wpisami, których zwykły program archiwizujący nie zapisze.
Rozpakowuje drzewo tar.gz i ZIP z nazwami UTF-8, oboma separatorami, bitami
wykonywania, dowiązaniami, ich łańcuchami i twardymi dowiązaniami oraz sprawdza
wykluczenia. Odrzucane wejście obejmuje nazwy wpisów i cele dowiązań wychodzące
poza katalog, zapis przez dowiązanie, powtórzone nazwy, każdy limit, nagłówek
ZIP z zaniżonym rozmiarem, uszkodzone dane, zły format i kompresję, nazwy spoza
UTF-8, nieobsługiwane rodzaje wpisów i błędne argumenty. Anulowanie zatrzymuje
się przy każdym odpytaniu, a wymuszone błędy alokacji muszą zwolnić całą pamięć.
Linux sprawdza też nieudany zapis przez `--wrap=write`; Windows nazwy urządzeń,
strumienie danych i nazwy różniące się tylko wielkością liter.

Na Windows test najpierw sprawdza, czy może tworzyć dowiązania symboliczne.
Bez trybu dewelopera albo uprawnienia sprawdza ścieżkę `HAL_EPERM` i wypisuje,
która wersja się wykonała. Etapy host, sanitizery, memcheck i clean budują
moduł; `./scripts/ensure_tools.sh` przygotowuje libarchive i zlib razem
z pozostałymi zależnościami. Kontrola zainstalowanego pakietu linkuje aplikację
C i C++ z `jb::archive` i porównuje zainstalowane licencje z przypiętymi
checkoutami.

## Testy pobierania

Z `JHBASE_DOWNLOAD=ON` program `test_download` uruchamia lokalne serwery HTTPS
i nie potrzebuje publicznej sieci. Serwerami TLS są procesy
`openssl s_server -HTTP`, więc strona serwera nie dzieli kodu z libcurl ani
z jego backendem TLS. Narzędzie openssl tworzy też przy każdym uruchomieniu
testowe CA, certyfikaty serwerów i listy CRL. Configure znajduje je przez
`find_program`: pakiet `openssl` na Linuksie, Git for Windows na Windows
(`usr/bin` albo `mingw64/bin` instalacji) albo ścieżkę z
`JHBASE_OPENSSL_EXECUTABLE`. Między klientem a serwerem stoją wątki testu:
jeden zamyka, wstrzymuje, przecina strumień TLS albo zatrzymuje go po części
treści, drugi odpowiada na `CONNECT` jako proxy, a trzeci udostępnia listy
CRL, które pobiera Schannel.

Zaufane pobranie trafia do celu, z plikiem CA, w ścieżkach ze spacjami i
znakami spoza ASCII; każdy przypadek sprawdza też, że nie został żaden plik
tymczasowy. Odrzucane przypadki to niezaufane CA, zła nazwa hosta, magazyn
systemowy, inny plik CA, brakujący plik CA, przekierowanie do zwykłego HTTP
(serwer HTTP nie może dostać żądania), inne schematy URL i proxy, błędne URL,
404, 403, 304, zbyt wiele przekierowań i oba limity rozmiaru. Odpowiedź 503,
ucięta treść i przecięty strumień TLS muszą się udać w kolejnej próbie,
`Retry-After` musi ją opóźnić, a timeout musi ograniczać wszystkie próby
razem, także gdy późniejsza próba zatrzyma się w trakcie treści. Anulowanie
kończy żądanie przed pierwszą próbą, zatrzymany handshake TLS, zatrzymany
transfer i oczekiwanie przed kolejną próbą. Test obejmuje też jawne proxy,
zmienne środowiskowe proxy, które bez niego nie mogą działać, proxy wymagające
danych Basic (407 bez nich), proxy oferujące tylko Digest (407 na każdej
platformie), proxy odpowiadające 502, proxy bez schematu z nazwą hosta
zaczynającą się od `ftp.` oraz dwa równoległe pobrania. Anulowanie, które
przyjdzie z ostatnim fragmentem, zachowuje poprzedni plik, a zerowy limit
rozmiaru odrzuca zapowiedziany bajt, który nigdy nie dociera. Na Linuksie
dochodzą nieudany, częściowy i zablokowany zapis przez `--wrap=write`
(zablokowany nie może zatrzymać wywołania dłużej niż do anulowania albo
terminu), nieudany i wolny zapis bufora na dysk przez `--wrap=fsync`, wątek
transferu, który startuje z opóźnieniem, oraz wyszukiwanie nazwy wolniejsze niż
limity przez `--wrap=getaddrinfo`, które nie może też zatrzymać sprzątania.
Callback postępu, który przekroczy termin, musi zostawić poprzedni plik. Test
sprawdza również, że `SIGPIPE` nie dociera do procesu, także zgłoszony w wątku
roboczym w trakcie transferu.
Na Windows dochodzą serwer CRL, który nigdy nie odpowiada i nie może zatrzymać
wywołania dłużej niż do anulowania albo limitu połączenia, oraz unieważniony
certyfikat serwera, który Schannel musi odrzucić po pobraniu listy CRL.

Etapy host, sanitizery, memcheck i clean budują moduł; etap host buduje go też
bez `JHBASE_SEND`, co daje inny libcurl. Memcheck uruchamia test pod Valgrindem
bez śledzenia procesów openssl. Kontrola zainstalowanego pakietu linkuje
aplikację C i C++ z `jb::download` i porównuje zainstalowaną licencję curl
z przypiętym checkoutem.

## Testy wysyłania

Z `JHBASE_SEND=ON` program `test_send` uruchamia w wątku lokalny serwer, który
mówi po SMTP albo odpowiada na jedno żądanie HTTPS, zapisuje każdy bajt od
klienta i stosuje reguły w rodzaju „odrzuć tego odbiorcę" lub „zamilknij po
wiadomości". Żadna wiadomość nie opuszcza komputera. Test sprawdza dokładną
treść nagłówków, zakodowane teksty, załączniki i kopertę, obie metody
logowania, logowanie odrzucone, powtórzone w odpowiedzi serwera i nieoferowane,
odmowę na każdym kroku sesji, nieczytelne teksty serwera, limity czasu,
anulowanie w chwili, gdy libcurl czeka w blokującym wywołaniu, oraz serwer,
który nie odpowiada na `QUIT`. Na Linuksie wstrzymuje też przez `--wrap` start
wątku, połączenie, handshake TLS oraz odczyt powitania i logowania. Błędne
adresy, próby wstrzyknięcia nagłówka, za długie pola i złe argumenty muszą
zostać odrzucone przed połączeniem.

Na Linuksie serwer obsługuje też TLS przez systemowy OpenSSL. Test obejmuje
wtedy STARTTLS, TLS od początku połączenia, serwer bez STARTTLS, złą nazwę
hosta, niezaufane CA i `jb_https_post`, także przez proxy, które otwiera tunel
albo go odmawia. Na Windows obejmuje SMTP bez
szyfrowania i kontrolę argumentów; TLS używa tam tej samej sprawdzanej
konfiguracji co test pobierania. Budują go i uruchamiają te same etapy bramki
co test pobierania.

## Kontrole commitów

`./runalltests.sh --prepare` uruchamia `./scripts/ensure_tools.sh`, żeby
zainstalować narzędzia. Ten skrypt ustawia `core.hooksPath` na katalog
`.githooks` z repozytorium. Aby skonfigurować go osobno, wykonaj
`git config core.hooksPath .githooks`. Hook `commit-msg` wymaga tematu
w formacie Conventional Commits (`type(scope): subject`, najwyżej 100 znaków).

Hook `pre-commit` normalizuje tekst w indeksie, formatuje C/C++ przez
clang-format i sprawdza przygotowane do commita drzewo: whitespace źródeł,
piny zależności, manifest Ryu oraz składnię skryptów. Kontrole dotyczą
zawartości indeksu, która może różnić się od drzewa roboczego. Etap `quality`
sprawdza też działanie hooków w tymczasowym repozytorium.

## Pomiary na urządzeniach

`scripts/measure_device.sh` mierzy bibliotekę na płytce. To osobny, jawnie
uruchamiany przebieg: bramka nigdy nie buduje, nie wgrywa ani nie czyta kodu
urządzeń, a domyślne kontrole pomijają `tests/device`.

Skrypt buduje archiwum biblioteki w profilu freestanding danej platformy,
linkuje je z firmware JaszczurHAL z `tests/device` i wgrywa na płytkę.
Firmware parsuje i zapisuje dokumenty z `tests/device/inputs`, czyta zawarte
w nich liczby i wypisuje raport. Skrypt dopisuje do niego, ile bajtów zajmuje
biblioteka w zlinkowanym obrazie, na podstawie mapy linkera.

Dla ESP32-S3 skrypt uruchamia `scripts/jh esp build` i `scripts/jh esp flash`
z tego samego katalogu HAL. Oba polecenia korzystają z tego samego projektu,
montażu i katalogu wynikowego. Przy wgrywaniu skrypt przekazuje też wybrany
port szeregowy. Opcja `--no-flash` kończy pracę przed szukaniem portu.

| Platforma | Montaże | Profil | Wgrywanie i port raportu |
| --- | --- | --- | --- |
| `rp2040` | `pico`, `picow` | `cortex-m0plus` | picotool z `.build/tools` HAL; port USB płytki |
| `rp2350-arm` | `pico2w` | `cortex-m33` | picotool z `.build/tools` HAL; port USB płytki |
| `rp2350-riscv` | `pico2-riscv` | `rp2350-riscv` | picotool z `.build/tools` HAL; port USB płytki |
| `stm32g474` | `nucleo`, `nucleo-canhat` | `cortex-m4` | OpenOCD przez ST-LINK; port szeregowy ST-LINK |
| `esp32s3` | `esp32s3-zero` | `esp32s3` | ESP-IDF przygotowany przez HAL; port USB Serial/JTAG |

```sh
./scripts/measure_device.sh --target rp2040 --assembly picow --serial <serial>
./scripts/measure_device.sh --target rp2350-arm --assembly pico2w --serial <serial>
./scripts/measure_device.sh --target rp2350-riscv --assembly pico2-riscv --serial <serial>
./scripts/measure_device.sh --target stm32g474 --assembly nucleo-canhat
./scripts/measure_device.sh --target esp32s3 --assembly esp32s3-zero
```

Skrypt potrzebuje checkoutu JaszczurHAL z zainstalowanymi narzędziami
(`--hal-root`, domyślnie `../JaszczurHAL`). Płytki RP wymagają też
`--serial`, czyli numeru wypisanego przez `picotool info -a` (`flash id` na
RP2040, `chipid` na RP2350): picotool wgrywa firmware tylko na tę płytkę,
a skrypt po tym numerze znajduje port raportu.
Płytka może czekać w trybie BOOTSEL albo działać z firmware JaszczurHAL, który
przechodzi w BOOTSEL, gdy skrypt zamknie jego port USB przy 1200 b/s.
`--port` zastępuje wykryty port szeregowy, a `--no-flash` tylko buduje
i wypisuje rozmiar. Buildy i `report.txt` zostają
w `tests/device/.build/<montaż>`. Dla ESP32-S3 skrypt odrzuca build ESP-IDF,
który nie używa toolchainu Xtensa przypiętego
w `third_party/xtensa_toolchain_version.conf`.

Archiwum i firmware muszą mieć to samo ABI. W buildach Pico SDK i STM32 skrypt
porównuje flagi maszynowe (opcje `-m`) pliku `app.c` z profilem i przerywa
pracę, gdy się różnią. Firmware RP2350 RISC-V kompiluje ten sam przypięty GCC
z `.build/tools`, który kompiluje archiwum.

Montaż `pico2-riscv` opisuje Pico 2 z diodą na GPIO25. Działa też na Pico 2 W,
ale dioda wtedy nie świeci, bo na tej płytce jest podłączona do CYW43, którego
HAL nie obsługuje w buildach RISC-V. O wyniku informuje wtedy tylko raport na
porcie szeregowym.

Każda linia `JBM case=` opisuje jeden przypadek:

- `ns` to czas jednego wywołania: najszybsza z pięciu serii trwających co
  najmniej 40 ms, przy włączonych przerwaniach.
- `stack` liczy bajty zapisane poniżej ramki pomiarowej, przy zamaskowanych
  przerwaniach. Wartości poniżej 16 B są nierozróżnialne (`baseline_stack` to
  puste wywołanie).
- `scratch_used` to najwyższy bajt scratch zapisany przez przypadek,
  a `scratch_required` to wartość z funkcji `*_workspace_size`.

`JBM size` podaje kod i stałe biblioteki (`flash`) oraz jej dane statyczne
(`ram`) w zlinkowanym obrazie. `JBM end` podsumowuje osiem niezależnych
sprawdzeń: poprawne zaokrąglenie wektorów binary32 i binary64, dokładne
porównanie liczb dziesiętnych, pełne zakresy uint64 i int64, zgodność measure
z parse, walidację UTF-8 oraz odczyt zapisanych liczb do tych samych bitów.
`result=PASS` wymaga wszystkich. Dioda miga podczas pomiaru, a potem raz na
sekundę przy PASS albo pięć razy na sekundę przy FAIL; dioda adresowalna
świeci na niebiesko, a potem na zielono albo czerwono.

## Pliki strumieniowe, blokady i katalogi tymczasowe

Istniejący test hosta obejmuje publikację porcjami, zachowanie mtime, porzucenie,
limity oraz odmowę publikacji po błędzie dopisania. Potomek Linuksa stosuje
rzeczywisty limit rozmiaru pliku, wymusza częściowy zapis i sprawdza odmowę publikacji.
Blokady są sprawdzane przez niezależne uchwyty i procesy, timeout/anulowanie,
zwolnienie podczas oczekiwania i sprzątanie OS po zakończeniu właściciela.
Testy katalogów obejmują prywatne uprawnienia/DACL, unikalność, ścieżki Unicode
oraz dowiązania dzieci poza własne drzewo. Próby błędów alokacji wymagają braku
pozostawionych plików i katalogów tymczasowych.

Regresja zakończenia procesu czeka na potwierdzone wyjście OS w callbacku danych,
a następnie wraca po deadline; bajty kolejki i normalny kod zakończenia muszą
zostać zachowane. Linux sprawdza też śmierć rodzica w izolowanym helperze
subreaper, błędy exec i wyczerpania deskryptorów oraz dziedziczoną maskę sygnałów.
Sprzątanie potomka używa bramki zwolnienia i obserwacji zakończenia OS zamiast
opóźnionego zapisu sprawdzanego po stałym sleep. Windows jawnie raportuje brak
uprawnienia do dowiązań jako niedostępny podprzypadek i kontynuuje testy ACL/katalogu.
