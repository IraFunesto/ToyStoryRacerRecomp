# PAL 60 Hz — note di lavoro

Obiettivo: l'eseguibile europeo (SLES_033.98) che gira a 60 Hz alla stessa
velocità della versione USA (SLUS_012.14), senza trapiantare codice USA. Ogni
modifica è una patch `[[recompiler.patch]]` in `game.toml` (id, address,
expected = istruzione EU originale, replacement, note).

Queste note servono anche per un futuro "più FPS senza accelerare il gioco".

## Come ragiona il gioco sul tempo

- Il motore usa un **delta di VBlank** per fotogramma: `0x800A9B94` (EU) /
  `0x800A9134` (USA). La maggior parte del movimento è già `x * delta`, quindi
  a 60 Hz va bene da sola.
- Il problema sono le **costanti scritte pensando a 50 Hz**: contatori di
  fotogrammi (fino a 50, 25, 100, 150, 500…), divisioni per 50, intervalli
  casuali (`rand * 50 >> 16`), velocità "per fotogramma" senza delta.
- La versione USA è lo stesso codice ricompilato per 60 Hz: per ogni costante
  EU c'è quasi sempre la corrispondente USA, che è il riferimento.
- Contatori utili: frame counter `0x800A9EA0` (+= delta), timer stella
  `0x800A97CC` (0..60), tempo di gara kart +584/+588 (+= 5*delta, 300 unità/s,
  già identico all'USA).
- Kart: array `0x800C1478` (USA `0x800C0A18`), passo 812 byte.

## Famiglie di patch (prefisso dell'id)

| prefisso | cosa | quante |
|---|---|---|
| `pal60-`  | immediati 50→60 ecc. trovati in automatico (prima passata) | 416 |
| `pal60d-` | divisioni: magic `/50` `0x51EB851F` → `/60` `0x44444445` (stesso sra), `/500` → `/600` `0x6D3A06D4` sra 8, ecc. | 153 |
| `pal60m-` | moltiplicazioni ×50 → ×60 e simili (catene sll/addu) | 126 |
| `pal60i-` | immediati presi dall'USA (slti/addiu: 50→60, 100→120, 650→780, 8192→7680…; 0x80071598 soglia inattività 1500→1800) | 68 |
| `pal60k-` | statistiche dei kart (0x800667E8) e moltiplicatore per kart ×128→×120 | 24 |
| `pal60c-` | catene shift-add: intervalli casuali ×50/×100/×150/×300 → ×60/×120/×180/×360, animazione selezione personaggi, timer delta×6→×5 | 28 |
| `pal60r-` | resto della divisione: moltiplicazione inversa ×50 → ×60 (0x80079E38) | 5 |
| `pal60s-` | rotazione della stella di transizione (resto ×600 e sra 8) | 6 |
| `pal60u-` | **porting di ogni altra differenza con l'USA** (non solo tempi): vedi sezione sotto | 268 |

Le altre famiglie (`ws-`, `pool-`, `charsel-`, `humans-`, `obj-`…) sono le
mod widescreen/split screen, **non** differenze PAL: non toccarle.

## Regole imparate (errori già fatti)

1. **Divisioni**: se cambi il magic devi controllare anche lo `sra` e la
   moltiplicazione inversa del resto (`q*50` → `q*60`). La stella girava 8×
   più veloce per uno `sra` rimasto vecchio. Strumento: `pal60_rem.py`.
2. **Registri rinominati**: EU e USA fanno la stessa cosa con registri diversi
   (t6 vs t7). Un confronto ingenuo prende l'immediato dell'istruzione vicina:
   così si erano rotte le facce sulla corda (passo tabella 20 → 1).
   Strumento di verifica: `pal60_audit.py` (BOGUS = l'originale EU è già uguale
   all'USA).
3. **Mai copiare posizioni o misure dall'USA**: l'HUD USA è ridisegnato
   (sprite armi 48x30 contro 51x32 EU, altre coordinate). Si convertono solo i
   tempi.
4. Le patch `ws-8004C360/364/384/3B0` (4000/7000/2398) sono la distanza di
   disegno widescreen, non roba PAL.
5. **Limiti di wrap a coppie**: confronto e somma/sottrazione dello stesso
   limite vanno cambiati insieme. Le nuvole del titolo tremavano perché a
   0x8004B414 il confronto era 7680 (USA) ma il wrap restava ±8192 (EU): la
   posizione rimbalzava. Tolto: il disegno EU usa periodo 512 px = 8192/16,
   quindi resta tutto EU.
6. `sll 5` su delta (0x80057C18/64) è identico in EU e USA: non va toccato.

7. **Regola dell'utente: ogni differenza con l'USA va portata**, qualunque
   sia (non solo i tempi). Restano EU solo: geometria degli sprite legata a
   texture EU diverse (HUD armi 0x8007F71C) e codice della scelta lingua
   (tabelle `lb -26592(...)`, 0x8006498C +128/+256 per lingua 4/5,
   0x8003ABF4/0x8003AFD4/0x80034E04 testi), offset di indirizzi dati.
8. Quando riscrivi un blocco: controlla con `brin.py <lo-hi>` che nessun salto
   da fuori finisca dentro, e conserva il ritorno di `jal` (l'istruzione dopo
   il delay slot). I controlli `break` della divisione si possono togliere.

9. **Prima passata automatica (`pal60-`) da ricontrollare per contenuto**: il
   confronto con l'USA copiava anche valori che non sono tempi. Tolti:
   0x80064CEC (ciclo dei 15 file audio EU: con 7 come l'USA mancavano le voci
   spagnole e olandesi), 0x800355C4, 0x800395F4, 0x8003AD00, 0x8003E6EC
   (istruzioni non allineate); 0x80038214 corretto (limite 60, non 300); dal
   plugin tolta 0x800A9820 (lingua iniziale inglese). Strumento:
   `pal60_audit3.py` (contesto ±4 istruzioni contro l'USA).

## Versione francese (versions/PAL60FrDe)

Copia di versions/FrDe + le patch di PAL60 portate su SLES_033.97 da
`pal60_frde.py` (mappa `tools/map_SLES-03397.json`; istruzioni spostate prese
dalla versione FrDe del blocco, salti mappati, gp-relativi mappati), più
`tsr_pal60.c` con gli indirizzi dati mappati, CMake, manifest. Carte di memoria
condivise con FrDe (`memcard_dir = "../FrDe/saves"`). Rigenerare dopo ogni
modifica a PAL60: `python pal60_tools/pal60_frde.py`, poi riscrivere la
sezione PAL 60 del game.toml francese.

## Scelta di versione

`plugins/tsr_versions.c`: standard pal / ntsc / pal60. PAL60 e PAL60FrDe hanno
lo stesso disco della loro versione PAL; si sceglie prima lo stesso disco.
Gli state.toml dei build PAL60 devono avere `standard = "pal60"`.

## Porting dall'USA (`pal60u-`)

- 0x8006CAC8.. telecamera orbitale: delta·4096/150 come USA.
- 0x80042B48 e 0x80041D00 spinta tra kart: `/27307` (×1.2) invece di `>>15`
  (arrotondamento verso −∞ invece di verso 0 sui negativi, differenza ≤1).
- 0x80083820 maschera flag 0xc7→0xef; 0x800818DC `0x800A9628 = -8`.
- Display: 0x8005D890 offset y 0; 0x8005D42C altezze 240; 0x8005CD80
  framebuffer h 240, rettangoli di pulizia 256, valore 120 (era 128).
- 0x80057868.. accumulatori dell'oscillazione (×2040/3960/2640/1020/660).
- 0x80074A38/0x80074AB0 animazione selezione: (a1 mod 270)/6 (la riscrittura
  precedente era rotta).
- Menu 0x8003B8B4: offset −12 (era −13), niente −80 a 0x8003B9B4, ×120 a
  0x8003D734, dissolvenze 60−v e ×60 (0x8003ED44, 0x8003EDFC), luminosità
  `t ? t : (128−x)·60>>7` (0x8003CC9C, 0x8003EB0C), sprite (128−x)·120>>7 e
  animazione (frame mod 36)/6 (0x8003EF80).
- 0x8003718C: ×59 (era ×63), ×119 e +60 (era ×127, +64).
- 0x800619E8/0x80061A40: seconda soglia 60 (era 50).

## Strumenti (cartella `pal60_tools/`)

- `pal60_img.py` — `load()` restituisce l'immagine EU con le patch applicate.
- `pal60_div3.py` — EU/USA caricati, `eu2us()` per le funzioni.
- `pal60_imm.py` — differenze di immediati per funzione (allineamento difflib).
- `pal60_chain.py` — moltiplicatori prima di ogni `mult`, EU contro USA.
- `pal60_sa.py` — catene shift-add (×N senza `mult`), EU contro USA.
- `pal60_rem.py` — divisioni: divisore contro costante del resto.
- `pal60_audit.py` — controllo di tutte le patch contro l'USA.
- `pal60_fdiff.py <EUfunc>` / `sbs.py <eu> <us> <n>` — confronto a fianco.
- `steertest.py`, `loadtime.py` — prove a due finestre (EU60 a sinistra, USA a
  destra) con gara automatica (`TSR_AUTORACE`).

## Verificato

- Sterzata: yaw durante la sterzata uguale all'USA entro ~10 unità.
- Contatore +806 del kart (tetto 60), tempo di gara (300/s), stella (durata e
  rotazione), facce sulla corda, HUD armi.
- Caricamenti: tutti istantanei in entrambe (plugin `tsr_disc_files.c`); la
  durata della stella chiusa differisce di 0.1–0.3 s in modo non costante, cioè
  dipende dai dati caricati e dagli stream audio, non da un'attesa sbagliata.
  Dopo le patch `pal60c-` (in particolare il timer delta×6→×5 a 0x8006187C)
  la velocità dei caricamenti è risultata, provando a mano, molto più simile
  all'USA; anche l'animazione di caricamento del salvataggio.

## Ancora aperto / non portato

- `0x8007F71C` HUD armi: ridisegnato in USA, convertiti solo i tempi.
- 0x8004B444 nuvole: periodo di disegno 512 (EU) contro 480 (USA), serve più
  spazio di quello disponibile; per ora EU (il wrap 8192 è coerente).
- (Chiusi, nessuna differenza reale) 0x8004AC4C: l'EU scrive gp+1926/1928 e
  salta oltre, l'USA salta sulla propria `sh v0,1864(gp)` con lo stesso valore.
  0x8007E78C: i nop sono la nostra patch `charsel-light` (c'è anche in USA);
  il confronto usa l'exe USA senza mod.

## Verso più FPS (idea)

Il lavoro è lo stesso, generalizzato: ogni costante "per fotogramma" va scalata
per `Hz / 50`. Con le famiglie sopra c'è già l'elenco completo dei punti che
dipendono dalla frequenza: per 120 Hz basterebbe ricalcolarle (×2.4 invece di
×1.2) partendo dagli originali EU (`expected`) invece che dai valori USA, più
far girare il VBlank del runtime a 120.

### Correzione PAL60FrDe (2026-12-11): indirizzi dati nelle patch riscritte
Nella selezione livello del francese mancavano testi, anteprima e soldatini: la
patch `pal60u-8003EED8` (luminosità sprite del menu) è una parola *nuova* che legge
un dato (`lh v0,-26682(v0)`) dove l'originale aveva `lui a0,0x800b`. Lo script di
mappatura adatta solo gli indirizzi presenti nella parola originale, quindi la
lasciava con l'offset EU. Corretti a mano in versions/PAL60FrDe/game.toml:
- `8003EED8` -> `lh v0,-26942(v0)` (EU -26682)
- `80047E54` -> `addiu a1,at,19580` (EU 19844, valore per-kart in gara)
`pal60_tools/pal60_frde.py` ora segnala (DATAADDR) ogni parola nuova di load/store/addiu
con offset grande non mappato: controllarle a mano a ogni nuova mappatura.
