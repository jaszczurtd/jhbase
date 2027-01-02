# Serwer WebSocket

[websocket.h](../../include/jb/websocket.h) pozwala wymieniać wiadomości
tekstowe i binarne z kilkoma klientami. Serwer przyjmuje zamaskowane
wiadomości mieszczące się w jednej ramce, odpowiada na ping i obsługuje
ramki zamknięcia. Korzysta z tego samego [transportu](http_server.md#transport)
co serwer HTTP. Każdemu serwerowi przydziel osobne gniazdo nasłuchujące,
konfigurację i pamięć.

## Odsyłanie wiadomości

Otwórz gniazdo nasłuchujące, przekaż jego transport i kontekst do `start`
i sprawdź, czy funkcja zwróciła `HAL_OK`. W tym przykładzie serwer przyjmuje
dwóch klientów na ścieżce `/ws` i odsyła wiadomości do 256 bajtów. Pomija
odpowiedź, jeśli w buforze transportu nie ma miejsca.

```c
#include <jb/websocket.h>

static jb_websocket_t server;
static _Alignas(void *) unsigned char memory[JB_WEBSOCKET_MEMORY_SIZE(2, 510, 256, 524)];

static void echo(jb_websocket_client_t client, jb_websocket_message_type_t type,
                 const uint8_t *data, size_t length, void *user) {
  (void)user;
  (void)jb_websocket_send(&server, client, type, data, length);
}

hal_status_t start(const jb_transport_t *transport, void *listener) {
  static jb_websocket_config_t config;
  config = (jb_websocket_config_t){
      .transport = transport, .transport_context = listener, .path = "/ws",
      .max_clients = 2, .max_request = 510, .max_payload = 256, .frame_capacity = 524,
      .first_byte_timeout_ms = 5000, .handshake_timeout_ms = 15000, .idle_timeout_ms = 5000,
      .client_idle_timeout_ms = 30000, .finish_partial_frames = true};
  const jb_websocket_callbacks_t callbacks = {.on_message = echo};
  hal_status_t status = jb_websocket_init(&server, &config, memory, sizeof(memory));
  if (status != HAL_OK)
    return status;
  return jb_websocket_set_callbacks(&server, &callbacks, NULL);
}
```

Wywołuj `jb_websocket_poll(&server)` regularnie z jednego zadania. Serwer
porównuje ścieżkę bez parametrów zapytania i wywołuje `on_connect` po wysłaniu
całej odpowiedzi 101. Klient zajmuje miejsce już podczas uzgadniania połączenia.
W przykładzie ma 5 sekund na pierwszy bajt, 5 sekund między odczytami
i 15 sekund na całe żądanie. Serwer sprawdza te limity przed odczytem.
Wartość zero wyłącza dany limit.

W każdym wywołaniu serwer najpierw obsługuje połączonych klientów, a potem
przyjmuje nowych. Gdy użytkownik odświeży stronę, nowe połączenie może więc
zająć miejsce starego jeszcze w tym samym wywołaniu, które odczytało jego koniec.

W callbacku możesz wysłać odpowiedź lub zamknąć połączenia. Skopiuj treść
wiadomości, jeśli potrzebujesz jej po zakończeniu callbacku. Aby zatrzymać
serwer, wywołaj `jb_websocket_close_clients(&server)` i zamknij gniazdo
nasłuchujące. Możesz to zrobić także w callbacku. Po rozłączeniu ten sam numer
może otrzymać inny klient.

## Klienci, którzy zniknęli

Telefon, który wyjdzie poza zasięg Wi-Fi, nie zamknie swojego połączenia.
Dzięki `client_idle_timeout_ms` taki klient nie zajmuje miejsca bez końca.
Gdy przez połowę tego czasu nie nadejdzie żaden bajt, serwer wysyła ping,
na który przeglądarka odpowiada sama. Jeśli przez drugą połowę nadal nic nie
przyjdzie, serwer usuwa klienta i przekazuje kod 1006 do `on_disconnect`.
Wartość zero wyłącza tę kontrolę.

## Połączenia tylko z własnej strony

Przeglądarka pozwala połączyć się z serwerem dowolnej stronie WWW, nawet gdy
serwer jest dostępny tylko w sieci lokalnej. W `on_upgrade` możesz odczytać
nagłówki żądania i zdecydować, czy serwer ma przyjąć połączenie. Ten callback
dostaje dozwolony adres, np. `http://device.local`, przez `user`:

```c
static hal_status_t check_origin(const jb_websocket_request_t *request, void *user) {
  const char *origin = jb_websocket_request_get_header(request, "Origin");
  return origin == NULL || strcmp(origin, (const char *)user) == 0 ? HAL_OK : HAL_EAUTH;
}
```

Gdy callback zwróci status inny niż `HAL_OK`, klient dostaje odpowiedź 403.
Strona nie może zmienić nagłówka `Origin`, który wysyła przeglądarka. Inne
programy mogą go pominąć albo wpisać dowolną wartość, więc ta kontrola
nie zastępuje logowania.

## Pamięć i wysyłanie

Zachowaj konfigurację, transport, kontekst i pamięć przez cały czas pracy
serwera. Jeśli ustalasz limity podczas działania programu, oblicz potrzebny
rozmiar funkcją `jb_websocket_memory_size` i przekaż bufor o wyrównaniu
wskaźnika. Dla każdego klienta serwer używa tego samego bufora do odbioru
żądania i późniejszych ramek. Oprócz ładunku ramka potrzebuje co najmniej
ośmiu bajtów na nagłówek i maskę. Wszyscy klienci korzystają z jednego
bufora nadawczego.
Limit ładunku obejmuje też ramki sterujące. Na kod zamknięcia potrzeba co
najmniej dwóch bajtów. Przy limicie jednego bajtu serwer zamyka połączenie
bez wysyłania ramki, a po odebraniu dwubajtowego kodu zgłasza 1009.

Gdy bufor transportu się zapełnia, zwykle przyjmuje tylko początek ramki.
Po włączeniu `finish_partial_frames` serwer zachowuje resztę i wysyła ją
w następnych wywołaniach `jb_websocket_poll`, a `jb_websocket_send` zwraca
`HAL_OK`. Jeśli przy zamykaniu klienta reszta nadal się nie mieści, przepada,
a `jb_websocket_close` zwraca `HAL_EIO`. Pole `frame_capacity` musi przy tej
opcji mieć co najmniej `2 * max_payload + 12` bajtów. Bez niej serwer zamyka
połączenie, przekazuje kod 1006 do `on_disconnect` i zwraca `HAL_EIO`, tak jak
po błędzie zapisu.

`HAL_EAGAIN` oznacza, że nie wyszedł żaden bajt wiadomości i możesz ponowić
próbę później. Przy rozgłaszaniu serwer próbuje wysłać wiadomość do każdego
połączonego klienta i zwraca pierwszy błąd. W `sent_count` podaje liczbę
udanych wysyłek.

Serwer odpowiada na ping ramką pong w tym samym wywołaniu `jb_websocket_poll`.
Jeśli nie może od razu zacząć jej wysyłać, pomija tę odpowiedź i utrzymuje
połączenie. Kolejne wywołanie nie ponawia wysyłki.

## Tekst i kody zamknięcia

Gdy klient wyśle tekst z błędnym UTF-8, serwer zamyka połączenie kodem 1007
i nie wywołuje `on_message`. Zadbaj o poprawność własnych tekstów, bo ich
serwer nie sprawdza.

`jb_websocket_close` przekazuje do `on_disconnect` dowolny kod, ale ramka
zamknięcia może zawierać tylko kody 1000-1003, 1007-1014 i 3000-4999. Przy
innych serwer wysyła ramkę bez kodu. Klient, który przyśle niedozwolony kod,
dostaje 1002.
