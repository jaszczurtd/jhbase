# Serwer HTTP i pliki

[http_server.h](../../include/jb/http_server.h) odpowiada na żądania HTTP/1.1
na dowolnym rodzaju połączenia, a [http_files.h](../../include/jb/http_files.h)
dodaje pobieranie i wysyłanie plików. Oba moduły to przenośny kod C11, działają
też w C++17 i obywają się bez sterty i wątków: program sam wywołuje funkcję
odpytującą i daje całą pamięć. Ten sam kod pracuje w firmware i w programach
na komputerze.

## Serwer

Połączenia i czas dostarcza [transport](#transport), limity są w konfiguracji,
a rozmiar bufora na pamięć oblicza makro.

```c
enum { ROUTES = 8, ROUTE_PATH = 64, CLIENTS = 2, REQUEST = 1024, HEADERS = 12, HEAD = 512, BODY = 2048 };

static const jb_http_server_config_t config = {
    .transport = &my_transport,
    .transport_context = &my_listener,
    .max_routes = ROUTES,
    .max_route_path = ROUTE_PATH,
    .max_clients = CLIENTS,
    .max_request = REQUEST,
    .max_request_headers = HEADERS,
    .max_response_headers = 8,
    .max_response_head = HEAD,
    .max_response_body = BODY,
    .first_byte_timeout_ms = 5000,
    .request_timeout_ms = 15000,
    .idle_timeout_ms = 5000,
    .response_timeout_ms = 15000,
};
static _Alignas(void *) unsigned char memory[JB_HTTP_SERVER_MEMORY_SIZE(
    ROUTES, ROUTE_PATH, CLIENTS, REQUEST, HEADERS, HEAD, BODY)];
static jb_http_server_t server;

static hal_status_t show_status(const jb_http_request_t *request, jb_http_response_t *response,
                                void *user) {
  (void)request;
  (void)jb_http_response_set_content_type(response, "application/json");
  return jb_http_response_write_str(response, (const char *)user);
}

hal_status_t start(void) {
  hal_status_t status = jb_http_server_init(&server, &config, memory, sizeof(memory));
  if (status == HAL_OK)
    status = jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/status", show_status,
                                  "{\"ready\":true}");
  return status;
}
```

W pętli głównej wywołuj `jb_http_server_poll(&server)`. Funkcja przyjmuje
klientów, czyta to, co nadeszło, uruchamia handlery i wysyła tyle, ile
połączenia przyjmą. Na nic przy tym nie czeka, więc powolny klient nie
wstrzymuje pozostałych. Konfiguracja musi istnieć dłużej niż serwer, dlatego
zwykle jest stałą.

Gdy wszystkie `max_clients` miejsca są zajęte, serwer od razu zamyka kolejne
połączenie. Miejsce zwolnione w trakcie wywołania jeszcze w nim przejmuje
czekający klient. Połączenie, które klient zakończył, zanim serwer zdążył je przyjąć,
nie zajmuje miejsca, więc klienci, którzy zrezygnowali, nie wypychają czekającego
za nimi. Na całe żądanie, które dotarło przed tym końcem, serwer nadal odpowiada.

Dokładna ścieżka ma pierwszeństwo przed prefiksem, a dłuższy prefiks przed
krótszym. Prefiks `/files` obejmuje `/files` i `/files/a`, ale nie `/files2`.

## Żądania i odpowiedzi

Jedno połączenie to jedno żądanie; po odpowiedzi serwer je zamyka. Całe żądanie,
razem z nagłówkami i treścią, musi się zmieścić w `max_request` bajtach, inaczej
klient dostaje 413. Treść wymaga nagłówka `Content-Length`. Na
`Transfer-Encoding`, powtórzony `Content-Length`, wiersz nagłówka, który nie
zaczyna się od nazwy z dwukropkiem zaraz za nią, bajt NUL w nagłówkach oraz CR
lub LF, który nie kończy tam wiersza, serwer odpowiada 400, bo inny program
mógłby w takim żądaniu znaleźć koniec w innym miejscu. Bajty za kompletnym
żądaniem są pomijane.

Żądanie, które nie dotrze w całości w czasie podanym w konfiguracji, dostaje
odpowiedź 408. Serwer sprawdza te limity przed odczytem, więc bajty zastane po
limicie już się nie liczą. Wywołuj funkcję odpytującą częściej niż wynosi
najkrótszy limit i pamiętaj, że powolny handler zużywa czas pozostałych
klientów. Odpowiedź na HEAD nigdy nie ma treści, także wtedy, gdy zgłasza błąd.

Handler dostaje ścieżkę bez zapytania, dokładnie taką, jaką przysłał klient, czyli
bez dekodowania procentowego. `body` może zawierać dowolne bajty, a ich liczbę
podaje `body_len`. Wskaźniki z żądania są ważne do powrotu z handlera.

Odpowiedź zaczyna jako puste `200 OK` typu `text/plain`. Wiersz statusu
i nagłówki muszą się zmieścić w `max_response_head`, a treść
w `max_response_body`. Funkcje budujące odpowiedź sprawdzają te limity od razu,
a odrzucone wywołanie niczego nie zmienia. `Content-Length` zawsze liczy się
z tyloma cyframi, ile ma `max_response_body`, także przy krótkiej albo pustej
treści, dzięki czemu treść zapisana później nie wydłuży nagłówków ponad limit.
Funkcje nie przyjmują też znaków CR i LF w opisie statusu, typie treści
i wartościach nagłówków, więc tekst od klienta nie dopisze własnych nagłówków.
Odrzucają również nagłówki, które serwer wysyła sam, na przykład
`Content-Length`. Gdy handler zwróci błąd, klient zamiast przygotowanej treści
dostaje 500.

Handler może dodawać i usuwać ścieżki oraz wywołać
`jb_http_server_close_clients()`. Potem może też zamknąć gniazdo nasłuchujące,
bo trwające wywołanie nie przyjmuje już nowych połączeń.
Zagnieżdżone `jb_http_server_poll()` nic nie robi. Jeden serwer należy do
jednego wątku, a osobne serwery są od siebie niezależne.

## Pliki

Obsługa plików rejestruje swoje ścieżki w serwerze i sięga do danych przez
callbacki, może więc udostępniać system plików we flashu, katalog na komputerze
albo pamięć.

```c
static const jb_http_files_config_t files_config = {
    .server = &server, .max_mounts = 1, .max_path = 127, .max_read = 512};
static _Alignas(void *) unsigned char files_memory[JB_HTTP_FILES_MEMORY_SIZE(1, 127)];
static jb_http_files_t files;

hal_status_t serve_directory(void) {
  static const jb_http_mount_config_t mount = {
      .url_prefix = "/files",
      .fs_root = "/www",
      .enable_upload = true,
      .stat = my_stat,
      .read = my_read,
      .write = my_write,
      .authorize_upload = my_authorize,
  };
  const hal_status_t status =
      jb_http_files_init(&files, &files_config, files_memory, sizeof(files_memory));
  return status == HAL_OK ? jb_http_files_mount(&files, &mount) : status;
}
```

`GET /files/a.css` czyta `/www/a.css`, a ścieżka zakończona ukośnikiem daje
`index.html`. Typ treści wynika z rozszerzenia, chyba że wybierze go callback
`stat`. Każdy plik ma ETag utworzony ze ścieżki, rozmiaru i czasu modyfikacji.
Klient, który odeśle go w `If-None-Match`, dostaje 304. Moduł dodaje nagłówki
`ETag` i `Cache-Control`, więc `max_response_headers` musi wynosić co najmniej 2.
Plik musi się zmieścić w `max_response_body`; większy kończy się odpowiedzią 413.
Gdy któryś z tych nagłówków albo tekst, na przykład `Uploaded`, nie mieści się
w limitach serwera, klient dostaje ten sam status bez niego.

Plik od klienta przychodzi jako PUT z zawartością w treści albo jako formularz
`multipart/form-data` wysłany metodą POST na `/upload`. Formularz może nieść
kilka plików, a jego pole `path` wskazuje katalog dla plików, które są za nim.
Zapis wymaga callbacku `authorize_upload`, który dostaje nagłówki i adres
klienta. Jest wywoływany, gdy dotrze całe żądanie, a zanim moduł zajrzy do treści
i cokolwiek zapisze. Dwa katalogi z zapisem potrzebują różnych wartości
`upload_path`, bo późniejszy przejmuje ścieżkę.

Ścieżki są dekodowane procentowo jeden raz. Segmenty `.` i `..`, odwrotny ukośnik
i znak NUL moduł odrzuca, zanim sięgnie do danych, więc żądanie nie wyjdzie
poza katalog, który udostępniasz. Dowiązania symboliczne to już sprawa callbacków.

Formularz jest przetwarzany część po części. Jeśli dalsza część jest uszkodzona,
klient dostaje błąd, choć wcześniejsze pliki są już zapisane.

`jb_http_files_clear()` kończy obsługę plików: usuwa ścieżki wszystkich katalogów.
Wywołaj je, zanim zniknie pamięć modułu, jeśli serwer działa dłużej.

## Transport

[transport.h](../../include/jb/transport.h) wymienia sześć operacji: przyjęcie
połączenia, odbiór, wysłanie, sprawdzenie połączenia, zamknięcie i odczyt zegara
w milisekundach. Żadna nie może czekać; `HAL_EAGAIN` oznacza, że nic nie nadeszło
albo że bufor nadawczy jest pełny. Połączenie uchodzi za zakończone dopiero
wtedy, gdy nie ma już odebranych bajtów do odczytania. Program sam otwiera
gniazdo nasłuchujące i podaje je jako kontekst. Program na komputerze ma gotowy
transport dla [portu TCP](sockets.md#serwer-http-na-porcie). W ten sam sposób można dodać połączenie szyfrowane:
jego odbiór i wysyłanie operują na odszyfrowanych bajtach.

Serwer nie ma własnego szyfrowania, haseł ani sesji. W sieci, z której korzystają
też inni, dodaj je w transporcie i w handlerach.

## Pamięć i kompilacja w firmware

`JB_HTTP_SERVER_MEMORY_SIZE` i `JB_HTTP_FILES_MEMORY_SIZE` to wyrażenia stałe
dla buforów statycznych. Nie wykrywają przepełnienia. Gdy limity są znane dopiero
podczas działania, użyj `jb_http_server_memory_size()`
i `jb_http_files_memory_size()`, które je sprawdzają.

Oba moduły należą do `jb::base`. Biblioteka firmware'u, która z niej nie
korzysta, może je skompilować do własnego archiwum:
[sources.cmake](../../cmake/sources.cmake) ustawia
`JHBASE_HTTP_SERVER_SOURCES` i `JHBASE_HTTP_FILES_SOURCES`. Obsługa plików
potrzebuje obu list.
