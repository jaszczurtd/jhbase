# Gniazda TCP i UDP

[socket.h](../../include/jb/socket.h) daje na Linuksie, w Windows i na lwIP ten
sam zestaw funkcji TCP i UDP, z wynikami typu `hal_status_t`. Gniazda pochodzą
z puli w pamięci, którą podaje program. Moduł nie używa sterty i nie uruchamia
wątków. Włącz `JHBASE_HOST=ON` i zlinkuj `jb::host`; firmware opisuje
[ostatnia sekcja](#firmware).

## Pula

Pula potrzebuje pamięci na gniazda, blokady, zegara i sprawdzenia, czy sieć jest
gotowa. W programie na komputerze dostarcza je
[socket_host.h](../../include/jb/socket_host.h):

```c
static jb_mutex_t lock = JB_MUTEX_INIT;
static jb_socket_t sockets[4];
static jb_socket_pool_t pool;

hal_status_t ask(const jb_net_endpoint_t *remote, char *answer, size_t capacity, size_t *length) {
  jb_socket_t *socket;
  size_t sent;
  hal_status_t status =
      jb_socket_pool_init(&pool, sockets, COUNTOF(sockets), &jb_socket_host_hooks, &lock);
  if (status == HAL_OK)
    status = jb_tcp_open(&pool, &socket);
  if (status != HAL_OK)
    return status;
  status = jb_tcp_connect(socket, remote, 5000);
  if (status == HAL_OK)
    status = jb_tcp_send(socket, "status\n", 7, &sent);
  if (status == HAL_OK)
    status = jb_tcp_receive(socket, answer, capacity, 5000, length);
  jb_tcp_close(socket);
  return status;
}
```

Każde połączenie i każdy listener zajmuje jedno miejsce w puli. Gdy wszystkie są
zajęte, otwarcie gniazda daje `HAL_ENOMEM`.

## Połączenia

`jb_tcp_connect` daje połączenie zestawione w podanym czasie. Potem zwraca
`HAL_ETIMEOUT`, a próba trwa dalej. Kolejne wywołanie dla tego samego adresu
znów na nią czeka albo podaje połączenie, które powstało w międzyczasie. Dla
gniazda przyjętego przez listener jest to adres klienta. Żeby połączyć się bez
czekania, wywołaj `jb_tcp_connect_start`, a potem `jb_tcp_connect_poll`, dopóki
wynikiem jest `HAL_EAGAIN`.

`jb_tcp_send` nigdy nie czeka. Przekazuje systemowi tyle bajtów, ile ten
przyjmie, i zwraca ich liczbę, więc resztę wyślij później. `jb_tcp_receive`
czeka najwyżej podany czas. `HAL_OK` z zerem bajtów oznacza koniec danych
wysłanych przez drugą stronę, a `HAL_EIO` zerwane połączenie. Zerwanie, które
pierwsza zauważy funkcja wysyłająca, gniazdo pamięta: odbiorca też je zobaczy,
po bajtach, które zdążyły nadejść; Windows te bajty porzuca.

`jb_tcp_close` wraca od razu, a system dostarcza jeszcze bajty, które przyjął.
Druga strona może stracić ich resztę, jeśli sama nadal wysyła albo gdy z jej
danych ponad 8192 bajty czekają jeszcze na odczyt: system zrywa wtedy
połączenie. Gdy ma to znaczenie, odbieraj, dopóki druga strona nie skończy
wysyłać, i dopiero wtedy zamknij gniazdo.

Przy czasie równym zero funkcja zwraca `HAL_EAGAIN`, gdy nic nie jest gotowe.
`JB_NET_TIMEOUT_FOREVER` oznacza czekanie bez limitu. Przy każdym innym czasie
wywołanie po jego upływie niczego nie zabiera: bajty, datagramy i połączenia,
które znajdzie za późno, na przykład na obciążonym komputerze, zostają dla
następnego.

## Listenery i UDP

Listener albo gniazdo UDP związane z portem 0 dostaje port wybrany przez system,
a odczytuje go `jb_socket_local_port`. Zajęty port daje `HAL_EBUSY`; na Linuksie
program uruchomiony ponownie może od razu zająć swój poprzedni port. Listener
na adresie IPv6 `::` na Linuksie przyjmuje też klientów IPv4; na Windows otwórz
dla nich drugi.

Gniazdo UDP wysyła i odbiera po `jb_udp_bind`. Datagram dłuższy od bufora
zostaje ucięty. Wysyłanie na adres rozgłoszeniowy wymaga
`jb_udp_set_broadcast`.

## Nazwy

`jb_net_resolve` pyta system o adresy nazwy i podaje każdy z nich raz. Gdy nie
mieszczą się w tablicy, zwraca `HAL_EOVERFLOW` i potrzebną liczbę miejsc.
Wywołanie może trwać wiele sekund i nie da się go przerwać, więc program, który
ma w tym czasie reagować, powinien uruchomić je w [wątku](host.md#wątki).

## Kilka wątków

Wątki mogą dzielić pulę, a także jedno gniazdo, na przykład jeden wysyła, a drugi
odbiera. Nie zamykaj gniazda, gdy inny wątek jest w trakcie wywołania z tym
gniazdem. Najpierw zakończ to wywołanie funkcją `jb_tcp_shutdown` albo
`jb_socket_pool_shutdown`, która kończy wszystkie gniazda puli. Czekające
wywołanie zauważa to w ciągu około 50 ms, a po zakończeniu puli zwraca
`HAL_ECANCELED`.

## Serwer HTTP na porcie

[socket_transport.h](../../include/jb/socket_transport.h) łączy
[serwer HTTP](http_server.md) z listenerem. Transportem w konfiguracji jest
wtedy `jb_socket_transport`, a jego kontekstem `jb_socket_transport_t`:

```c
static jb_socket_transport_t listener;

static const jb_http_server_config_t config = {
    .transport = &jb_socket_transport,
    .transport_context = &listener,
    /* limity i czasy jak w opisie serwera HTTP */
};

hal_status_t listen_on(uint16_t port) {
  const jb_net_endpoint_t local = {JB_NET_AF_INET, {127, 0, 0, 1}, JB_NET_IPV4_BYTES, port, 0};
  return jb_socket_transport_open(&listener, &pool, &local, 8);
}
```

Pula potrzebuje jednego miejsca na listener i po jednym na każdego klienta.
Dodatkowe miejsce pozwala serwerowi zamknąć połączenie klienta, który przyszedł,
gdy wszystkie miejsca są zajęte; bez niego robi to pula. Na koniec wywołaj
`jb_http_server_close_clients`, a potem `jb_socket_transport_close`.

Pod adresem `127.0.0.1` łączą się tylko programy z tego samego komputera. Przy
`0.0.0.0` może się połączyć każdy komputer, który ma do niego dostęp przez sieć,
a ani połączenia, ani serwera nie chroni wtedy szyfrowanie ani hasło.

## Firmware

Projekt firmware z lwIP kompiluje `JHBASE_SOCKET_SOURCES` z
[sources.cmake](../../cmake/sources.cmake) z definicją `JB_SOCKET_LWIP` i podaje
własne funkcje puli. Kod wywołuje funkcje gniazd lwIP, więc lwIP potrzebuje
`LWIP_SOCKET`. Czas funkcji `ready`, na przykład na uruchomienie sieci, wlicza
się do limitu `jb_tcp_connect`. `jb_net_resolve` i transport serwera HTTP należą
do `jb::host`, a `jb_net_resolve_check` pozwala funkcji w firmware tak samo
sprawdzić argumenty.
