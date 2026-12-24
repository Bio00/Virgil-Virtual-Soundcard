# VVS su iPad: studio di fattibilità

Stato: bozza, 11 novembre 2026, branch `feature/ipad`.

## Cosa può essere VVS su iPadOS

Su iPadOS non si possono installare driver audio di sistema (niente AudioServerPlugIn,
niente daemon root). Quindi VVS **non può essere una scheda audio virtuale per tutte le app**,
come succede su Mac. Le strade possibili sono queste:

| Forma | Cosa fa | Difficoltà |
|---|---|---|
| **A. App standalone** (consigliata come primo passo) | Inferno, PTP e motore Virgil girano dentro l'app. Ricezione Dante → uscita dell'iPad (cuffie, interfaccia USB). Ingresso dell'iPad → trasmissione Dante. Usa AVAudioEngine/RemoteIO e `AdaptiveBridge` (resampler già nel repo) tra il clock dell'iPad e il clock PTP. | media |
| **B. AUv3 "Virgil I/O"** per AUM, Cubasis, Loopy ecc. | Un plugin che, dentro l'host, manda e riceve canali Dante. L'app contenitore tiene vivo Inferno e scambia l'audio con l'estensione tramite memoria condivisa nell'App Group. È il modo più vicino a una "scheda audio" su iPad. | alta |
| **C. Inferno dentro l'AUv3** | Ogni istanza del plugin è un dispositivo Dante. È più semplice di B, ma la vita del processo dipende dall'host e il permesso Rete locale nelle estensioni è delicato. | media-alta, rischiosa |

Proposta: A per il prototipo; B in seguito, se A funziona su un iPad reale.

## Requisiti Apple

- **Entitlement multicast `com.apple.developer.networking.multicast`: indispensabile.**
  Da iOS 14 un'app che invia o riceve multicast con socket BSD ha bisogno di questo
  entitlement, che va chiesto ad Apple con un modulo e che Apple deve approvare.
  - **PTP:** Dante usa PTPv1 in multicast su `224.0.1.129`, porte 319/320. Senza
    entitlement l'iPad non riceve i Sync del WING e quindi non si sincronizza.
    Non c'è un'alternativa unicast, quindi **senza entitlement l'app non funziona su un iPad reale**.
  - **mDNS:** Inferno pubblica i servizi `_netaudio-*` con un mDNS proprio (`searchfire`,
    multicast 5353). Con l'entitlement va bene così. In alternativa si possono
    pubblicare e cercare i servizi con `dns_sd` (DNSServiceRegister/Browse), che non
    richiede l'entitlement ma richiede `NSBonjourServices` in Info.plist. Però, senza
    l'entitlement, il PTP resta bloccato.
  - Anche i flussi audio Dante multicast e i messaggi di controllo multicast (8700-8708) ne hanno bisogno.
    I flussi unicast, che sono quelli predefiniti delle sottoscrizioni, no.
- **Permesso "Rete locale":** serve `NSLocalNetworkUsageDescription` in Info.plist.
  L'utente lo accetta al primo avvio.
- **Porte 319/320 (< 1024):** su Darwin, da macOS 10.14 / iOS 12, un processo non root può
  fare bind su porte basse. È da verificare su iPad, ma non mi aspetto problemi.
- **Audio in background:** `UIBackgroundModes = audio` e una AVAudioSession attiva con
  l'engine in esecuzione. Finché l'audio gira, l'app e i suoi thread di rete restano vivi.
  Se l'engine si ferma (per esempio per un'interruzione o una chiamata), iOS può
  sospendere l'app e il dispositivo sparisce da Dante Controller.
- **Rete:** usare l'Ethernet cablata, con un adattatore USB-C Ethernet sull'iPad. Su Wi-Fi
  Dante non è adatto: PTP con jitter di millisecondi e perdite di pacchetti.
- **Precisione PTP:** su iPad non ci sono timestamp hardware. Valgono le stesse condizioni
  del Mac senza timestamp hardware (timestamp del kernel se `SO_TIMESTAMP_MONOTONIC` è
  disponibile nell'SDK iOS, da verificare).
- **Account e distribuzione:**
  - Per installare sull'iPad basta anche l'account gratuito (personal team), ma l'app
    scade dopo 7 giorni e **non può avere l'entitlement multicast**.
  - Per chiedere l'entitlement serve l'**Apple Developer Program** a pagamento (99 €/anno).
  - App Store: Inferno è GPL-3/AGPL. La GPL e i termini dell'App Store sono
    notoriamente incompatibili (caso VLC). Per uso personale (Xcode, ad hoc) non è un problema.
- **Simulatore:** usa lo stack di rete del Mac, dove l'entitlement e la privacy di rete
  locale non vengono applicati. Il prototipo nel simulatore può quindi comparire in
  Dante Controller sul Mac (con virgild fermo, o con `alt_port`/`process_id` diversi,
  perché le porte PTP sono condivise). Questo è utile per lo sviluppo, ma **non prova**
  che l'app funzioni su un iPad reale.

## Toolchain su questo Mac (verificato)

- **Xcode.app non è installato.** C'è solo CommandLineTools e manca l'SDK iOS
  (`xcrun --sdk iphoneos` fallisce). Senza Xcode non si può linkare nulla per iOS, né per
  il simulatore. Bisogna installarlo dall'App Store o da developer.apple.com e poi eseguire
  `sudo xcode-select -s /Applications/Xcode.app`.
- **Spazio su disco: circa 19 GB liberi.** Xcode occupa circa 12-15 GB e il runtime del
  simulatore iOS altri 8-10 GB. Va liberato spazio prima.
- **Target Rust:** prima mancavano. Ho installato `aarch64-apple-ios` e `aarch64-apple-ios-sim` con rustup.

## Inferno compila per iOS? (verificato con `cargo check --target aarch64-apple-ios`)

Senza modifiche no. Con tre piccole patch il bridge passa il type-check:

1. `netdev 0.32` non compila su iOS (`libc::RTAX_MAX`). Aggiornando a `0.47` compila, e
   `netdev::mac::MacAddr` diventa `netdev::MacAddr`.
2. `clock-steering` non compila su iOS (`adjtime`, `clock_settime`). Inferno ne usa solo il
   tipo `Timestamp`, che si può sostituire con una struct locale.
3. Su iOS il MAC address è nascosto (`02:00:00:00:00:00`). L'ID del dispositivo Dante
   va generato in modo casuale e salvato, altrimenti tutti gli iPad avrebbero lo stesso ID.

Resta da fare: la cartella di stato (`platform_dirs`) va puntata alla sandbox dell'app.
Il link vero e il codice C++ (`net.cpp` include `net/if_media.h`; `shm.cpp` usa
`shm_open`, che nella sandbox è limitato) si possono verificare solo con l'SDK iOS.

## Piano del prototipo (dopo l'approvazione)

1. Patch Rust 1-3 dietro `cfg(target_os = "ios")`, quando possibile senza cambiare il comportamento su Mac,
   Windows e Linux. Poi `cargo test --lib` e `ctest` restano verdi.
2. `ios/`: progetto Xcode (generato con XcodeGen o scritto a mano) con un'app SwiftUI e
   una libreria `VirgilCore` (C++/ObjC++):
   - `PtpClock` (da `ptp.cpp`) → `vg_dante_set_clock`;
   - `vg_dante_start` con 2 canali TX e 2 RX, rings in memoria (senza shm);
   - AVAudioEngine: ingresso → `AdaptiveBridge` → ring TX; ring RX → `AdaptiveBridge` → uscita;
   - interfaccia: nome del dispositivo, IP (scelta dell'interfaccia), stato PTP, contatori RX/TX.
3. Build della libreria Rust con `cargo build --target aarch64-apple-ios-sim` (script di build in Xcode).
4. Prova nel simulatore con Dante Controller sul Mac. Poi, con account ed entitlement, su iPad con Ethernet.

## Rischi principali

- L'entitlement multicast dipende da Apple: tempi e approvazione sono fuori dal nostro controllo.
- Il jitter dello scheduling iOS sui thread di rete: va misurato. La policy time-constraint di
  Mach esiste anche su iOS.
- L'app si sospende quando l'audio si ferma: il comportamento in background va provato a lungo.
