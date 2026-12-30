# Wysyłanie wiadomości

`jb/send.h` wysyła pocztę przez SMTP i pojedyncze żądania HTTPS POST z programów
hosta na Linuksie i Windows. Włącz `JHBASE_HOST=ON`, `JHBASE_DOWNLOAD=ON`
i `JHBASE_SEND=ON`, a potem linkuj `jb::send`. Moduł korzysta z tego samego
libcurl, weryfikacji TLS i wątku roboczego co [`jb::download`](download.md);
wywołaj `jb_download_global_init()` przed pierwszą wiadomością
i `jb_download_global_cleanup()` po ostatniej.

Każde wywołanie wysyła raz. Powtórzona wiadomość dotarłaby podwójnie, więc moduł
nigdy nie ponawia próby, a po przekroczeniu czasu, anulowaniu lub zerwanym
połączeniu odbiorca mógł już przyjąć wiadomość.

## Poczta

`jb_mail_send(server, mail, options, result)` łączy się bezpośrednio z jednym
serwerem SMTP i pomija ustawienia proxy ze środowiska:

- `server.security` wybiera ochronę połączenia. Domyślne `JB_MAIL_STARTTLS`
  przechodzi na TLS przed logowaniem i kończy wywołanie, gdy serwer nie oferuje
  STARTTLS. `JB_MAIL_TLS` zaczyna od TLS, jak na porcie 465.
  `JB_MAIL_PLAINTEXT` niczego nie szyfruje.
- Z ustawionym `server.user` wiadomość wychodzi tylko po udanym logowaniu przez
  `PLAIN` albo `LOGIN`. Serwer, który nie oferuje logowania, daje `HAL_EAUTH`.
- `mail.from` to jeden adres, a `mail.to` lista rozdzielona przecinkami, każdy
  jako `user@host` albo `Nazwa <user@host>`. Nazwę z przecinkiem ujmij
  w cudzysłów. Samo `user` oznacza skrzynkę na tym serwerze, np. `root` na
  lokalnym serwerze poczty.
- `mail.subject`, `mail.body` i nazwy są w UTF-8. Moduł sam je koduje i dodaje
  nagłówek `Date`.
- Załącznik ma nazwę ze znaków ASCII, opcjonalny typ zawartości i bajty
  w pamięci. Nazwa i typ mają najwyżej po 255 znaków, a adres 254.
- Jeden odrzucony odbiorca kończy wywołanie. `mail.allow_refused_recipients`
  wysyła wiadomość, gdy serwer przyjmie przynajmniej jednego.

```c
const jb_mail_server_t server = {
    .host = "smtp.example.org", .port = 587, .user = "robot", .password = password};
const jb_mail_t mail = {.from = "Robot <robot@example.org>",
                        .to = "me@example.org",
                        .subject = "Nightly build",
                        .body = "All tests passed.\n"};
const jb_send_options_t options = {.connect_timeout_ms = 30000, .timeout_ms = 120000};
jb_send_result_t result;
if (jb_mail_send(&server, &mail, &options, &result) != HAL_OK)
  fprintf(stderr, "mail failed (SMTP %u): %s\n", (unsigned)result.reply, result.message);
```

Odmowa tymczasowa (odpowiedź 4xx) daje `HAL_EAGAIN` na każdym kroku sesji.
Odrzucone lub wymagane logowanie daje `HAL_EAUTH`, a inna odmowa `HAL_EPROTO`.
`result.reply` zawiera ostatni kod odpowiedzi, a `result.message` tekst serwera.
Znaki sterujące i bajty spoza UTF-8 zastępuje w nim `?`, a tekst powtarzający
hasło zostaje pominięty. Adresy i teksty ze znakami
sterującymi dają `HAL_EINVAL` przed połączeniem; `mail.body` może zawierać
końce wierszy i tabulatory.

## HTTPS POST

`jb_https_post(request, options, result)` wysyła `request.body` pod URL `https`
i kopiuje treść odpowiedzi do `request.response`, także przy statusie błędu.
Dłuższa odpowiedź zostaje ucięta i ustawia `result.response_cut`. Moduł nie
podąża za przekierowaniami. Żądanie i odpowiedź mogą używać jednego bufora.
Status spoza 2xx daje te same kody co przy pobieraniu, a `result.reply` zawiera
jego wartość. Z `use_proxy_environment` libcurl stosuje `https_proxy`,
`all_proxy` i `no_proxy`. Proxy, które odmówi połączenia, daje kod swojego
statusu, a `result.reply` zawiera wtedy ten status.

Diagnostyka nigdy nie powtarza URL, bo usługi takie jak Telegram mają w nim
token.

## Limity i TLS

`options.connect_timeout_ms` i `options.timeout_ms` są wymagane. Pierwszy
obejmuje rozwiązanie nazwy, TCP i TLS, a dla poczty także powitanie i logowanie.
Drugi liczy się od wejścia do funkcji, więc obejmuje przygotowanie wiadomości.
Wątek wywołujący pilnuje obu i odpytuje `options.canceled` przed transferem,
a potem co najmniej co 50 ms. Wywołanie anulowane albo spóźnione przed
transferem niczego nie wysyła. Gdy blokujące wywołanie zatrzyma wątek roboczy,
funkcja wraca w ciągu około 0,3 s po limicie, a `jb_download_global_cleanup`
czeka na ten wątek. Limity nie przerywają samego startu wątku roboczego: gdy
system go wstrzyma, wywołanie wraca po starcie wątku i po limicie niczego
nie wysyła.

Certyfikat i nazwa hosta serwera są zawsze sprawdzane. `options.ca_file`
zastępuje magazyn systemowy plikiem PEM, co opisuje
[TLS i zaufanie](download.md#tls-i-zaufanie).
