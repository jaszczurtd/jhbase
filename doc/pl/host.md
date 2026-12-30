# Pliki, procesy, porty szeregowe i konfiguracja JSON na hoście

API `jb/file.h` odczytuje pliki, wyznacza ścieżki UTF-8 i zapisuje całe pliki
wynikowe na Linuksie oraz Windows. Włącz `JHBASE_HOST=ON` i linkuj `jb::host`.
Implementacja wymaga kompilatora i runtime C++17; funkcje publiczne można
wywoływać z C11. Alokacje hosta i nagłówki systemowe pozostają poza `jb::base`.
Opcja jest domyślnie wyłączona i wymaga targetu Linux lub Windows.
Osobny [target filesystem](filesystem.md), `jb::filesystem`, implementuje
operacje katalogowe i ścieżki w C11 bez runtime C++. Zawiera również
`jb_path_resolve` i alokator heap dla [kontenerów C](containers.md).

```sh
cmake -S . -B .build/host -G Ninja -DCMAKE_BUILD_TYPE=Release -DJHBASE_HOST=ON
cmake --build .build/host
ctest --test-dir .build/host --output-on-failure
```

Instalację wykonuje `cmake --install`. Pakiet eksportuje `jb::host`, gdy był
budowany z tą opcją. Aplikacja w C potrzebuje także linkera i runtime C++.
Pakiet zawierający wyłącznie statusy nie dołącza kodu hosta.

## Porty szeregowe

`jb_serial_visit` z `jb/serial.h` podaje te same porty szeregowe i te same
wartości co `serial.tools.list_ports.comports()` z pyserial 3.5. Rekord
zawiera nazwę urządzenia, opis, identyfikator sprzętu, VID i PID USB, numer
seryjny, położenie, producenta, produkt i opis interfejsu. Pole, dla którego
pyserial podaje `None`, ma wartość `NULL`. Na Linuksie nazwa urządzenia jest
ścieżką w `/dev`, a na Windows wartością PortName urządzenia. Windows nie
podaje produktu ani opisu interfejsu; `bus_description` zawiera opis, który
magistrala USB zgłasza dla urządzenia, czyli nazwę produktu.

Ciągi UTF-8 są ważne w czasie wywołania callbacku. Skopiuj wartości, które
chcesz zachować. Callback może przerwać enumerację, zwracając status inny niż
`HAL_OK`.

Enumeracja czyta sysfs na Linuksie lub drzewo Plug and Play na Windows
bez otwierania portu. Gdy pyserial zgłasza wyjątek dla całej listy,
`jb_serial_visit` pomija dany port albo traktuje niepoprawny tekst jako
brakujący; przypadki opisuje `jb/serial.h`. Jedno urządzenie może udostępniać
kilka portów o tej samej tożsamości USB. Wynik może się zmienić przy
podłączeniu lub odłączeniu urządzenia.

Nagłówek `jb/serial.h` udostępnia port w konfiguracji 8N1 bez kontroli
przepływu. Na Linuksie podaj bezwzględną ścieżkę urządzenia, a na Windows
nazwę taką jak `COM12`. Linux zakłada blokadę zgodną z pyserial. Windows
otwiera port na wyłączność. Dostępne prędkości i sterowanie liniami zależą
od urządzenia i drivera. Ustaw DTR i RTS przez `jb_serial_set_lines`, jeśli
potrzebujesz określonego stanu. Na Linuksie ostatnie zamknięcie portu zwykle
opuszcza obie linie (flaga HUPCL). Po `jb_serial_set_hangup(port, false)`
linie zachowują ustawiony stan także po `jb_serial_close`. Windows nie ma
takiego ustawienia i zwraca `HAL_EUNSUPPORTED`.

`jb_serial_set_format` zmienia prędkość, liczbę bitów danych, parzystość
i liczbę bitów stopu otwartego portu bez jego zamykania. DTR, RTS, kontrola
przepływu i ustawienie hangup pozostają bez zmian. Bajt z błędem parzystości
nadal trafia do `jb_serial_read`, tak jak w pyserial. Format odrzucony przez
driver, np. 5 bitów danych z 2 bitami stopu na Windows, daje `HAL_EINVAL`.

`jb_serial_read` i `jb_serial_write` zwracają status i zapisują liczbę
przesłanych bajtów w `count`. Udana operacja może przesłać mniej bajtów niż
żądano. Odczyt z timeoutem równym zero zwraca `HAL_EAGAIN`, gdy nie ma
gotowych danych. Zapis niepustego bufora wymaga dodatniego timeoutu. Zapis
pustego bufora kończy się powodzeniem i daje `count` równe zero także przy
zerowym timeoucie. Wykonuj operacje na jednym uchwycie po kolei i zwolnij go
przez `jb_serial_close`.

## Odczyt i ścieżki

`jb_file_read(path, max_bytes, out)` czyta zwykły plik bez zmiany bajtów,
także NUL i CRLF. Wyzeruj `jb_file_data_t` przed pierwszym odczytem i zwolnij
go przez `jb_file_release` przed ponownym użyciem. Błąd zachowuje pusty wynik;
zajęty obiekt daje `HAL_ESTATE`. Limit rozmiaru jest sprawdzany przed alokacją
oraz podczas odczytu, również gdy plik rośnie. Odczyt podąża za istniejącymi
linkami; plik innego rodzaju daje `HAL_ETYPE`. Można wywołać `jb_file_release(NULL)`.

`jb_path_resolve(base, path, buffer, capacity, required)` wymaga jawnej,
bezwzględnej ścieżki bazowej. Łączy i porządkuje składniki ścieżki bez odczytu
linków i zmiany katalogu roboczego procesu. Ścieżki podlegają regułom systemu
hosta i pozostają w UTF-8; ta operacja leksykalna nie wywołuje API Windows z UTF-16.
Ścieżki względne wobec dysku Windows są odrzucane. `(NULL,0)` mierzy wynik
wraz z terminatorem NUL. Za mały bufor daje `HAL_EOVERFLOW`; funkcja podaje
pełny wymagany rozmiar i zachowuje wszystkie bajty bufora.

## Porównanie i zapis

`jb_file_write_atomic(path, data, length, check_only, changed)` najpierw
porównuje całą zawartość bajt po bajcie. Identyczny plik zachowuje mtime. Tryb sprawdzania ustawia
`changed`, gdy wyniku brakuje lub ma inną treść; nie tworzy katalogów ani
plików tymczasowych. Wywołujący decyduje, czy różnica oznacza błąd kontroli.

Zapis tworzy brakujące katalogi nadrzędne i osobny plik tymczasowy obok celu.
Przed podmianą zapisuje wszystkie bajty, wykonuje flush i zamyka plik.
POSIX wykonuje też flush katalogu nadrzędnego; Windows używa `FlushFileBuffers`
i `MoveFileExW(REPLACE_EXISTING | WRITE_THROUGH)`. Błąd usuwa plik tymczasowy.
Nowy plik POSIX dostaje tryb `0666` ograniczony przez umask. Podmiana
zwykłego pliku zachowuje jego bity rwx. Końcowy symlink, reparse point lub
cel innego rodzaju jest odrzucany. Katalogi nadrzędne mogą prowadzić przez istniejące linki, więc API
nie ogranicza niezaufanych ścieżek do jednego katalogu.

`jb_file_write_atomic_mode(path, data, length, check_only, mode, changed)`
zapisuje tak samo, a dodatkowo ustawia bity uprawnień POSIX wyniku na `mode`
(najwyżej `0777`). Zapisany plik dostaje dokładnie `mode`, niezależnie od
umask. Przy identycznej treści i innych bitach uprawnień, także setuid, setgid
i sticky, funkcja zmienia tylko tryb, zachowuje mtime i zgłasza
`changed=true`; tryb sprawdzania zgłasza to bez zmiany pliku. Tryb zmienia
przez deskryptor porównanego pliku, otwartego bez podążania za końcowym
linkiem, więc ścieżka podmieniona w międzyczasie nie przenosi zmiany na inny
plik, a potem wykonuje fsync tego deskryptora. Gdy ten fsync albo późniejsze
zamknięcie się nie uda, błąd wraca z `changed=true`: nowe bity są widoczne,
ale mogą nie przetrwać awarii. Windows pomija `mode`, więc identyczna treść
zostaje tam bez zmian.

Wywołania nie blokują zewnętrznych edytorów. Przy równoległych zapisach
obowiązuje ostatnia udana podmiana. Błędy zachowują `changed`, poza błędem
flush katalogu POSIX już po podmianie: `changed=true` oznacza wtedy, że nowe
bajty są widoczne, lecz nie potwierdzono trwałości zapisu. Błąd nie usuwa nowo
utworzonych katalogów nadrzędnych. Nadal obowiązują ograniczenia systemu plików
i współdzielenia plików.

Funkcje, które mogą zakończyć się błędem, zwracają wspólny `hal_status_t`.
Błędny UTF-8 daje `HAL_EPROTO`, brak
pamięci `HAL_ENOMEM`, przekroczony limit `HAL_EOVERFLOW`, brak wejścia
`HAL_ENOENT`, a odmowa dostępu `HAL_EPERM`. Pozostałe błędy I/O dają `HAL_EIO`
lub `HAL_EBUSY`. Zajęty cel podmiany na Windows może też dać `HAL_EPERM`,
gdy system zgłasza odmowę dostępu. Każda granica API C przechwytuje wyjątki C++.

## Procesy potomne

`jb/process.h` udostępnia synchroniczne `jb_process_run(options, result)` przez
`jb::host`. Podaj bezwzględną ścieżkę programu i katalogu roboczego. Argumenty
to lista zakończona NULL, bez `argv[0]`; NULL oznacza brak argumentów.
API nie uruchamia powłoki ani nie szuka w PATH. Windows konwertuje UTF-8 na
UTF-16 i cytuje argumenty według reguł runtime Microsoft C. Program z własnym
parserem linii poleceń może interpretować je inaczej.

Wskaźnik środowiska równy NULL dziedziczy środowisko rodzica. Lista inna niż
NULL zastępuje je w całości; `{NULL}` daje puste środowisko. Wpisy mają postać
`NAME=VALUE`, a nazwy muszą być unikalne, bez rozróżniania wielkości liter na
Windows. Wywołanie nie zmienia cwd ani środowiska rodzica. Nie zmieniaj środowiska
rodzica równolegle z uruchamianiem procesu. Stdin potomka odczytuje EOF.

Oba potoki wyjściowe są opróżniane naprzemiennie z ograniczonymi buforami.
Opcjonalny callback otrzymuje porcje binarnych danych i identyfikator strumienia
w wątku wywołującym. Bajty zachowują kolejność w obrębie strumienia; API nie
ustala kolejności między stdout i stderr. NULL odrzuca dane, nadal opróżniając
potoki. Status inny niż `HAL_OK` kończy wywołanie z tym statusem. Callback
korzysta z pożyczonego bufora, musi szybko wracać i nie może rzucać wyjątków.

`timeout_ms` mierzy czas monotoniczny od chwili przed uruchomieniem; zero oznacza
oczekiwanie bez limitu. Opcjonalny callback anulowania jest sprawdzany przed
uruchomieniem i podczas oczekiwania. True daje `HAL_ECANCELED`. Inny wątek może
żądać anulowania przez atomowy stan należący do wywołującego. Uruchamianie,
sprzątanie systemowe i wykonanie callbacków nie mają gwarancji hard real-time.
Niezależne wywołania mogą działać równolegle; konteksty i synchronizacja
callbacków należą do wywołującego.

Wynik jest inicjalizowany także przy błędzie. `HAL_OK` oznacza zebranie procesu
i opróżnienie wyjścia, niezależnie od kodu zakończenia. Sprawdź `exit_code`
oraz `term_signal` na Linuksie. Windows zapisuje w `exit_code` także wymuszone
zakończenie przez OS; przy zatrzymanym wywołaniu nie jest to wynik aplikacji. `started` może być true przy błędzie exec na
Linuksie; pozostaje on błędem API z `native_error`, zamiast sukcesem z kodem
127. Reporter po stronie forka kończy się kodem 127 przed sygnałami cleanup,
zachowując błąd systemowy i zebrane pola zakończenia. Niepoprawne wejście
i błędy callbacków nie mają kodu błędu systemowego.
Timeout lub anulowanie rozpoznane przed zaobserwowaniem wyjścia pozostaje
statusem API, nawet gdy dziecko zakończy się naturalnie podczas sprzątania.
`HAL_ETIMEOUT` z `exited=true` i linuksowym `term_signal=0` jest więc poprawnym
wynikiem: pola zakończenia opisują zebrane dziecko, a nie dotrzymanie budżetu.
Błąd sprzątania grupy również zachowuje wynik zebranego procesu głównego.

Każdy potomek ma własną grupę procesów na Linuksie lub Windows Job Object.
Timeout, anulowanie, błąd callbacka lub I/O wymuszają zakończenie i zebranie
procesu głównego. Pozostali potomkowie są kończeni również po normalnym wyjściu
procesu głównego, więc odziedziczone potoki nie blokują końca wywołania.
Po zaobserwowaniu zakończenia API utrwala liczbę bajtów w kolejce i opróżnia
ją przed oceną timeoutu lub anulowania. Późniejsze zapisy innych procesów są
pomijane. Drenowanie może skończyć się po deadline; błąd callbacka wyjścia nadal
zatrzymuje wywołanie natychmiast. Dane pozostałe po zatrzymaniu mogą zostać odrzucone. API nie służy zatem do
uruchamiania trwałych usług w tle.

Na Linuksie anulowanie potomka, który już wykonał exec, zaczyna się od SIGINT,
jaki dostarczyłoby Ctrl+C w terminalu: API wysyła go do grupy procesów
potomka, odrzuca jego wyjście i czeka, aż proces główny się zakończy, a wszyscy
piszący zamkną potoki. Dopiero potem zabija grupę. Czeka najwyżej 5 sekund,
a krócej, gdy wcześniej skończy się timeout.
Program taki jak ninja, którego zadania działają we własnych grupach procesów,
po SIGINT sam je zatrzymuje; samo zabicie grupy zostawiłoby je uruchomione.
Timeout i błąd callbacka zabijają grupę od razu.

Potomek Linuksa, który celowo zmienia grupę lub sesję, opuszcza nadzór; API
nie zapewnia sandboxingu. Windows przypisuje wstrzymany proces do joba przed
rozpoczęciem wykonania i nie pozwala na breakaway. Pozostałe odziedziczone
uchwyty i deskryptory są wykluczane. Dalszych potomków zbiera ich rodzic
systemowy. Na Linuksie nie ignoruj SIGCHLD, nie ustawiaj `SA_NOCLDWAIT` ani
nie zbieraj tego procesu innym mechanizmem.

## Wątki

`jb/thread.h` uruchamia wątki i daje im blokady, zmienne warunkowe oraz zegar
przez `jb::host`. `jb_thread_start(&thread, entry, context)` wykonuje
`entry(context)` w nowym wątku. Każdy uruchomiony wątek zakończ dokładnie
jednym wywołaniem: `jb_thread_join` czeka na jego koniec, a `jb_thread_detach`
pozwala mu skończyć samodzielnie. `jb_thread_try_join` nigdy nie czeka: zwalnia
wątek, który się skończył, a dla działającego zwraca `false`. Odłączony wątek, który działa w chwili
zakończenia procesu, kończy się razem z nim.

`jb_mutex_t` to blokada dla jednego wątku naraz, bez rekurencji. `jb_cond_t`
pozwala wątkom czekać pod taką blokadą na zmianę stanu: `jb_cond_wait` czeka na
`jb_cond_notify_all`, a `jb_cond_wait_for` wraca także po limicie podanym w
milisekundach. Oba wywołania mogą wrócić bez powiadomienia, więc sprawdzaj
oczekiwany stan w pętli, a tam, gdzie liczy się łączny czas, prowadź własny
termin z `jb_monotonic_ms()`. `jb_sleep_ms` usypia wywołujący wątek.

Wszystkie trzy typy przechowują natywny obiekt platformy i nie wymagają
alokacji. Statyczną blokadę lub zmienną warunkową inicjalizuje `JB_MUTEX_INIT`
albo `JB_COND_INIT`; pozostałe obiekty przygotowują `jb_mutex_init`
i `jb_cond_init`, a zwalniają odpowiadające im funkcje destroy. Na Linuksie
zmienna z `jb_cond_init` mierzy limit zegarem monotonicznym, a zmienna
z `JB_COND_INIT` zegarem systemowym.

## Strumieniowy zapis atomowy

`jb_file_writer_begin(path, max_bytes, out)` tworzy tymczasowego sąsiada pliku
wskazanego bezwzględną ścieżką i tworzy brakujące katalogi nadrzędne. Wyzeruj
wskaźnik właściciela. `jb_file_writer_write` dopisuje dokładne bajty przy
ograniczonym zużyciu pamięci; limit obejmuje ich łączną liczbę, a zero pozwala
tylko na pusty plik. Błąd dopisania blokuje późniejszą publikację niepełnego wyniku.
`jb_file_writer_size` podaje liczbę dotąd dopisanych bajtów, także tych, które
nieudane dopisanie zdążyło zapisać przed błędem; kontrola limitu odrzuca
dopisanie, zanim którykolwiek jego bajt trafi do pliku.

`jb_file_writer_commit` opróżnia plik, porównuje oba pliki porcjami i zachowuje
mtime celu przy identycznej zawartości. W przeciwnym razie korzysta z tych samych
helperów publikacji i trwałości co `jb_file_write_atomic`, także do zachowania
uprawnień POSIX. Bity rwx istniejącego celu są odczytywane i stosowane przy
`begin`. Gdy plik docelowy jeszcze nie istnieje, plik tymczasowy żąda trybu
`0600` ograniczonego przez umask.
`jb_file_writer_abort` zamyka i usuwa plik tymczasowy bez publikacji. Commit
i abort zwalniają i zerują poprawnego właściciela także przy błędzie OS; niepoprawne argumenty commit pozostawiają właściciela. Błąd sprzątania
może pozostawić plik tymczasowy na dysku. Może go pozostawić również śmierć procesu.

`jb_file_writer_prepare` wykonuje zrzut na dysk i porównanie przed commitem,
a celu nie rusza. Użyj go, gdy decyzja o publikacji ma zapaść po tej wolnej
części, np. przy limicie czasu. Nieudane przygotowanie i dopisanie danych po
nim blokują commit. Zawartość jest porównywana tylko raz; identyczny cel
zostaje opublikowany na nowo, gdy zniknął albo zmienił się jego rozmiar lub
czas modyfikacji.

Commit ustawia `changed` według reguł API jednorazowego, także po publikacji,
po której zawiedzie fsync katalogu POSIX. Oba API odrzucają końcowe dowiązania,
reparse points i cele inne niż zwykły plik, podążają za linkami rodziców oraz nie
blokują innych piszących. Uchwyty mają jednego właściciela i wymagają serializacji
wywołań. API nie ograniczają wrogiej aktywności w systemie plików.

## Blokady plików

`jb_file_lock_acquire(path, timeout_ms, canceled, context, out)` otwiera trwały
zwykły plik bez obcinania zawartości i zakłada wyłączną blokadę OS. Ścieżka UTF-8
musi być bezwzględna, a katalog nadrzędny musi istnieć. Końcowe dowiązania i
reparse points są odrzucane. Wyzeruj właściciela; zajęty wynik daje `HAL_ESTATE`.
Linux używa `flock`, Windows blokuje pierwszy bajt przez `LockFileEx`.
Niezależne próby konkurują także wewnątrz jednego procesu. Nowy plik blokady
POSIX żąda trybu 0600 ograniczonego przez umask; istniejący zachowuje swój tryb.

Timeout zero oznacza jedną próbę i `HAL_EBUSY` przy zajęciu; `UINT32_MAX`
czeka bez końca. Inne wartości mierzą czas monotoniczny i dają `HAL_ETIMEOUT`.
Pierwsza próba blokady poprzedza sprawdzenie upływu czasu; anulowanie nadal
ma pierwszeństwo przed próbą. Kolejne próby uwzględniają termin.
Opcjonalny callback anulowania działa w wątku czekającym przed otwarciem oraz
podczas oczekiwania; true daje `HAL_ECANCELED`. Musi szybko wracać i nie może
rzucać wyjątków. Kontekst może być NULL; żądanie z innego wątku wymaga atomowego stanu.

`jb_file_lock_release` zwalnia i zeruje właściciela także przy błędzie zamknięcia.
NULL wskaźnika lub właściciela jest dozwolone. Zakończenie procesu również zwalnia
blokadę OS. Uchwyty nie są dziedziczone przez exec/CreateProcess; surowy fork POSIX
może je zachować. Nie usuwaj ani nie zastępuj pliku blokady, również po zwolnieniu:
czekający mogą nadal korzystać z jego starej tożsamości. Blokady wymagają współpracy
wywołujących i zachowują semantykę używanego systemu plików.

## Własne katalogi tymczasowe

`jb_temp_dir_create(parent, out)` tworzy unikalny katalog pod istniejącym rodzicem
wskazanym bezwzględną ścieżką UTF-8. Wyzeruj właściciela. Tryb POSIX wynosi 0700;
Windows używa chronionej DACL przyznającej dziedziczony pełny dostęp wyłącznie
bieżącemu użytkownikowi. Uprzywilejowany dostęp systemowy pozostaje możliwy.

`jb_temp_dir_path` pożycza bezwzględną ścieżkę UTF-8 do usunięcia; NULL daje NULL.
Przed `jb_temp_dir_remove` zatrzymaj użytkowników katalogu. Funkcja usuwa zawartość
i katalog rekurencyjnie, bez podążania za dowiązaniami dzieci. Sukces zwalnia i
zeruje właściciela; błąd pozostawia go do ponownej próby i może oznaczać częściowe
sprzątanie. NULL wskaźnika lub właściciela jest dozwolone. Nie zmieniaj nazwy ani
nie zastępuj katalogu głównego; nie zmieniaj wpisów równolegle ze sprzątaniem.
API nie chroni przed wrogimi zmianami systemu plików, a śmierć procesu nie usuwa katalogu.

## Drzewa konfiguracji JSON

[jb/json_tree.h](../../include/jb/json_tree.h) udostępnia własne, modyfikowalne
drzewo hostowe nad tym samym niemodyfikowalnym parserem JSON.
`jb_json_tree_create` kopiuje sparsowane poddrzewo, więc jego wejściowe bajty
i tokeny można potem zwolnić. `jb_json_tree_copy` kopiuje poddrzewo hostowe
z jawnymi limitami. Wyzeruj wskaźnik wynikowego właściciela i zwolnij go przez
`jb_json_tree_destroy`; zajęty wynik daje `HAL_ESTATE`. Reprezentacja korzysta
z płaskiej areny i iteracyjnego przechodzenia także przy głębokim zagnieżdżeniu.

Klucze i stringi zachowują zdekodowane bajty UTF-8, także NUL, bez NFC.
Liczby zachowują oryginalne tokeny: również integers poza uint64, zapis
wykładnika i ujemne zero.

`jb_json_tree_parse` wczytuje cały plik do nowego drzewa jednym wywołaniem.
Sam przydziela tokeny i scratch parsera w granicach `jb_json_limits_t`,
a potem buduje drzewo w granicach `jb_json_tree_limits_t`. Bez flag czyta
ścisły JSON tak jak `jb_json_parse`. Flagi odtwarzają sposób, w jaki pliki
czytały narzędzia HAL w Pythonie:

- `JB_JSON_TREE_COMMENTS` usuwa komentarze `//` i `/* */` poza stringami
  przed parsowaniem. Komentarz znika bez śladu, więc `1/**/2` daje `12`,
  a niezamknięty komentarz blokowy kończy dane.
- `JB_JSON_TREE_LAST_DUPLICATE` przyjmuje powtórzoną nazwę pola. Pole zostaje
  w miejscu pierwszego wystąpienia i dostaje wartość ostatniego, jak słownik
  z `json.loads`. Porównanie nazw kosztuje tyle samo co ścisłe wykrywanie
  duplikatów i podlega `max_key_compare_bytes` z `jb_json_limits_t`. Limity
  drzewa liczą tylko pola, które zostają.
- `JB_JSON_TREE_NONFINITE` przyjmuje `NaN`, `Infinity` i `-Infinity` jako
  liczby. Ich token zostaje w drzewie, a formatter zapisuje go bez zmian.

Całe wejście, łącznie z komentarzami, musi być poprawnym UTF-8 i nie może
zaczynać się od BOM; Python odrzuca oba przypadki. W odróżnieniu od Pythona
sekwencja `\u` z niesparowanym surogatem jest odrzucana, a głębokość
zagnieżdżenia ogranicza `max_depth`. Błędy parsowania podają offsety
w oryginalnym wejściu, razem z komentarzami. Przekroczenie limitów drzewa daje
`HAL_EOVERFLOW`, a kod błędu pozostaje `JB_JSON_ERROR_NONE`.

Korzeń pożycza `jb_json_tree_root`. Funkcje `type`, `count`, `find`, `at`,
`key`, `text` i `get_bool` czytają wartości bez konwersji typu. `at` przechodzi
obiekt w kolejności pól albo wybiera element tablicy; `key` czyta nazwę pola.
`text` pożycza zdekodowany string albo oryginalny token liczby. Widoki i spany
wymagają żywego, niezmienionego właściciela. Udana modyfikacja unieważnia
wszystkie jego widoki i spany, również te do niezmienionych pól.

`jb_json_tree_merge(tree, overlay)` scala obiekty rekurencyjnie. Tablice
i pozostałe wartości zastępują całą wartość bazową. Istniejące klucze zachowują
pozycje, a nowe są dopisywane w kolejności overlay. `set` zastępuje całe pole
obiektu głównego, `erase` usuwa pole, a `append` dopisuje element głównej
tablicy. Każda operacja kopiuje wartość wejściową, także należącą do zmienianego
drzewa. Modyfikacja zatwierdza tylko kompletną nową arenę: błąd zachowuje
poprzednią zawartość i jej widoki. Aby osobno zmienić zagnieżdżony obiekt,
skopiuj jego widok, zmodyfikuj tego właściciela i ustaw go ponownie w rodzicu.

`jb_json_tree_limits_t` ogranicza liczbę wartości wyniku, głębokość kontenerów,
łączną liczbę bajtów zdekodowanych kluczy/stringów i liczb oraz pracę porównań
kluczy. Skalar ma głębokość zero; zero nigdy nie oznacza braku limitu.
Przekroczenie limitu daje `HAL_EOVERFLOW`, brak pamięci `HAL_ENOMEM`, brak pola
`HAL_ENOENT`, a niewłaściwy rodzaj wartości `HAL_ETYPE`. Zwykłe odczyty zachowują
wyniki przy błędzie. Niezależne drzewa mogą działać równolegle; modyfikacja
wspólnego właściciela wymaga serializacji przez wywołującego.

`jb_json_tree_format` zapisuje poddrzewo przez `jb_json_sink_fn`. `indent`
przyjmuje 0 dla zapisu zwartego albo 2/4 spacje dla plików repozytorium.
`sort_keys` porządkuje zdekodowane klucze według punktów kodowych Unicode,
a `ensure_ascii` zapisuje małe cyfry szesnastkowe w sekwencjach Unicode,
w tym pary surogatów dla znaków spoza BMP. Zapis z wcięciami używa odstępów
i krótkich sekwencji sterujących jak Python, zachowując oryginalne tokeny
liczb. Puste kontenery pozostają `{}` i `[]`. Wynik nie ma końcowego LF ani
NUL; wywołujący dodaje je, jeśli wymaga tego format pliku.

Formatter używa podstawowego writera do zapisu stringów. Limit bajtów obejmuje
odstępy i sekwencje specjalne. Sink przyjmuje całą porcję, nie zachowuje
buforów, nie modyfikuje ani nie wywołuje ponownie formatowanego drzewa
i nie może rzucać wyjątków. `written` liczy przyjęte bajty także wtedy,
gdy późniejszy zapis zawiedzie. Wcześniejsze porcje mogą już być wysłane;
strumieniowy writer atomowy pozwala nie publikować częściowego pliku po
błędzie formatowania. Błędy sinka są przekazywane, a niezdefiniowane statusy
dają `HAL_EINTERNAL`.

## Szczegóły platform

Oba API hosta używają `jb_cancel_fn` z `jb/cancel.h`. Uruchomienie na Linuksie
dziedziczy maskę sygnałów wątku wywołującego i ignorowane sygnały; obsługiwane
handlery są resetowane według reguł exec. Biblioteka nie instaluje handlera SIGINT
rodzica. CLI wymagające uporządkowanego sprzątania przy Ctrl+C musi przekazać
żądanie anulowania i zaczekać na zakończenie run przed wyjściem.

Linux ustawia `PR_SET_PDEATHSIG(SIGKILL)` przed exec i sprawdza PID rodzica
po ustawieniu, uwzględniając śmierć procesu rodzica podczas przygotowania.
Chronione jest tylko bezpośrednie dziecko przy śmierci wątku uruchamiającego.
Ustawienie znika po forku dziecka, uprzywilejowanym exec lub odpowiedniej zmianie
poświadczeń; uruchomiony program może je też zmienić. Nie daje to sprzątania
całego joba Windows po nagłej śmierci wywołującego. Szczegóły opisują
[reguły sygnału śmierci rodzica Linux](https://man7.org/linux/man-pages/man2/PR_SET_PDEATHSIG.2const.html).

Windows na czas `CreateProcessW` wyłącza dialogi błędów loadera przez
`SetThreadErrorMode`, po czym przywraca poprzedni tryb wątku przy sukcesie lub
błędzie. Niepoprawne executable zwraca zatem błąd API zamiast czekać na dialog
u wywołującego bez interakcji użytkownika.

Windows konwertuje ścieżki na UTF-16, ale nie dodaje automatycznie `\\?\`.
Obowiązują limity OS oraz manifest i polityka długich ścieżek wywołującego
programu; obsługa UTF-8 sama nie gwarantuje długich ścieżek. Jawne ścieżki
rozszerzone muszą spełniać reguły konkretnego API Win32. Zobacz
[limity ścieżek Windows](https://learn.microsoft.com/en-us/windows/win32/fileio/maximum-file-path-limitation).
Nazwy tymczasowych plików i katalogów Windows zawierają 128 losowych bitów
z systemowego CNG; o własności nadal decyduje wyłączne utworzenie.

Błędy OS są mapowane wspólnie: nadmierne argumenty lub środowisko dają
`HAL_EOVERFLOW`, składnik ścieżki inny niż katalog `HAL_ENOENT`, niepoprawny format
executable `HAL_ETYPE`, przejściowy brak zasobów `HAL_EAGAIN`, a wyczerpanie
deskryptorów `HAL_ENOMEM`. Zajęty executable lub naruszenie współdzielenia
na Windows daje `HAL_EBUSY`. Wynik procesu zachowuje oryginalny kod błędu OS.
