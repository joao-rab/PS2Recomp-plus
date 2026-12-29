// UTF-8. Language codes persist in the setup INI.
typedef struct {
    const wchar_t *code,*name,*title,*language,*files,*browse,*log,*copy,*copied,
        *start,*play,*open,*ready,*running,*done,*failed,*quit_q,*longpath,*idle,*auto_cc,*download_q,
        *label[NF],*need[NF],*steps[5];
} Text;
static const Text languages[] = {
    {
        L"pt", L"Português (Brasil)", L"Instalação  ·  PS2Recomp Plus", L"Idioma", L"Arquivos e pastas", L"Procurar", L"Registro", L"Copiar", L"Copiado", L"Instalar", L"Jogar", L"Abrir pasta", L"Pronto para instalar", L"Instalando…", L"Instalação concluída", L"Falha na instalação. Confira o registro.", L"Interromper a instalação e fechar?", L"Caminho muito longo.",
        L"Experimental: recompila o jogo da sua própria ISO neste computador. Nem todo jogo vai compilar ou rodar.\r\n\r\nSe algo falhar, veja logs\\report.md na pasta do jogo. A ISO não é copiada.",
        L"vazio: usa o MinGW",
        L"Baixar o compilador MinGW (cerca de 250 MB, não precisa de instalação)? Ele é apagado no fim da instalação.",
        {L"Jogo  (ISO de PS2)", L"Compilador  (g++.exe, opcional)", L"Pasta do jogo"},
        {L"Escolha a ISO de um jogo.", L"", L"Escolha a pasta de instalação."},
        {L"Lendo o disco", L"Preparando o compilador", L"Mapeando e gerando o C++", L"Compilando", L"Ligando e instalando"}
    },
    {
        L"en", L"English", L"Setup  ·  PS2Recomp Plus", L"Language", L"Files and folders", L"Browse", L"Build log", L"Copy", L"Copied", L"Install", L"Play", L"Open folder", L"Ready to install", L"Installing…", L"Installation complete", L"Installation failed. Check the log.", L"Stop installation and close?", L"Path too long.",
        L"Experimental: recompiles the game from your own disc image on this computer. Not every game will build or run.\r\n\r\nWhen something fails, see logs\\report.md in the game folder. The ISO is not copied.",
        L"empty: MinGW will be used",
        L"Download the MinGW compiler (about 250 MB, needs no installing)? It is removed when the installation ends.",
        {L"Game  (PS2 ISO)", L"Compiler  (g++.exe, optional)", L"Game folder"},
        {L"Choose the disc image of a game.", L"", L"Choose the install folder."},
        {L"Reading the disc", L"Preparing the compiler", L"Mapping and generating the C++", L"Compiling", L"Linking and installing"}
    },
    {
        L"es", L"Español", L"Instalación  ·  PS2Recomp Plus", L"Idioma", L"Archivos y carpetas", L"Buscar", L"Registro", L"Copiar", L"Copiado", L"Instalar", L"Jugar", L"Abrir carpeta", L"Listo para instalar", L"Instalando…", L"Instalación completada", L"Error de instalación. Revisa el registro.", L"¿Detener la instalación y cerrar?", L"Ruta demasiado larga.",
        L"Experimental: recompila el juego desde tu propia ISO en este equipo. No todos los juegos compilan o funcionan.\r\n\r\nSi algo falla, mira logs\\report.md en la carpeta del juego. La ISO no se copia.",
        L"vacío: se usará MinGW",
        L"¿Descargar el compilador MinGW (unos 250 MB, no necesita instalación)? Se borra al terminar la instalación.",
        {L"Juego  (ISO de PS2)", L"Compilador  (g++.exe, opcional)", L"Carpeta del juego"},
        {L"Elige la ISO de un juego.", L"", L"Elige la carpeta de instalación."},
        {L"Leyendo el disco", L"Preparando el compilador", L"Analizando y generando el C++", L"Compilando", L"Ligando e instalando"}
    },
    {
        L"fr", L"Français", L"Installation  ·  PS2Recomp Plus", L"Langue", L"Fichiers et dossiers", L"Parcourir", L"Journal", L"Copier", L"Copié", L"Installer", L"Jouer", L"Ouvrir le dossier", L"Prêt à installer", L"Installation…", L"Installation terminée", L"Échec de l’installation. Voir le journal.", L"Arrêter l’installation et fermer ?", L"Chemin trop long.",
        L"Expérimental : recompile le jeu à partir de votre propre ISO sur cet ordinateur. Tous les jeux ne compilent ou ne fonctionnent pas.\r\n\r\nEn cas d’échec, consultez logs\\report.md dans le dossier du jeu. L’ISO n’est pas copiée.",
        L"vide : MinGW sera utilisé",
        L"Télécharger le compilateur MinGW (environ 250 Mo, sans installation) ? Il est supprimé à la fin de l’installation.",
        {L"Jeu  (ISO PS2)", L"Compilateur  (g++.exe, facultatif)", L"Dossier du jeu"},
        {L"Choisissez l’ISO d’un jeu.", L"", L"Choisissez le dossier d’installation."},
        {L"Lecture du disque", L"Préparation du compilateur", L"Analyse et génération du C++", L"Compilation", L"Édition des liens et installation"}
    },
    {
        L"de", L"Deutsch", L"Installation  ·  PS2Recomp Plus", L"Sprache", L"Dateien und Ordner", L"Durchsuchen", L"Protokoll", L"Kopieren", L"Kopiert", L"Installieren", L"Spielen", L"Ordner öffnen", L"Bereit zur Installation", L"Installiere…", L"Installation abgeschlossen", L"Installation fehlgeschlagen. Siehe Protokoll.", L"Installation abbrechen und schließen?", L"Pfad zu lang.",
        L"Experimentell: Das Spiel wird aus deiner eigenen ISO auf diesem Computer rekompiliert. Nicht jedes Spiel lässt sich bauen oder läuft.\r\n\r\nWenn etwas fehlschlägt, sieh dir logs\\report.md im Spielordner an. Die ISO wird nicht kopiert.",
        L"leer: MinGW wird verwendet",
        L"MinGW-Compiler herunterladen (etwa 250 MB, ohne Installation)? Er wird am Ende der Installation gelöscht.",
        {L"Spiel  (PS2-ISO)", L"Compiler  (g++.exe, optional)", L"Spielordner"},
        {L"Wähle die ISO eines Spiels.", L"", L"Wähle den Installationsordner."},
        {L"Disc wird gelesen", L"Compiler wird vorbereitet", L"C++ wird analysiert und erzeugt", L"Kompilieren", L"Linken und Installieren"}
    },
    {
        L"it", L"Italiano", L"Installazione  ·  PS2Recomp Plus", L"Lingua", L"File e cartelle", L"Sfoglia", L"Registro", L"Copia", L"Copiato", L"Installa", L"Gioca", L"Apri cartella", L"Pronto per l’installazione", L"Installazione…", L"Installazione completata", L"Installazione non riuscita. Controlla il registro.", L"Interrompere l’installazione e chiudere?", L"Percorso troppo lungo.",
        L"Sperimentale: ricompila il gioco dalla tua ISO su questo computer. Non tutti i giochi si compilano o funzionano.\r\n\r\nSe qualcosa non va, leggi logs\\report.md nella cartella del gioco. L’ISO non viene copiata.",
        L"vuoto: verrà usato MinGW",
        L"Scaricare il compilatore MinGW (circa 250 MB, non richiede installazione)? Viene eliminato al termine dell’installazione.",
        {L"Gioco  (ISO PS2)", L"Compilatore  (g++.exe, facoltativo)", L"Cartella del gioco"},
        {L"Scegli l’ISO di un gioco.", L"", L"Scegli la cartella di installazione."},
        {L"Lettura del disco", L"Preparazione del compilatore", L"Analisi e generazione del C++", L"Compilazione", L"Collegamento e installazione"}
    },
    {
        L"ja", L"日本語", L"セットアップ  ·  PS2Recomp Plus", L"言語", L"ファイルとフォルダー", L"参照", L"ログ", L"コピー", L"コピー済み", L"インストール", L"プレイ", L"フォルダーを開く", L"インストールの準備完了", L"インストール中…", L"インストールが完了しました", L"インストールに失敗しました。ログを確認してください。", L"インストールを中止して閉じますか？", L"パスが長すぎます。",
        L"実験的機能：お持ちのISOからゲームをこのコンピューターで再コンパイルします。すべてのゲームがビルドまたは動作するわけではありません。\r\n\r\n失敗した場合は、ゲームフォルダーの logs\\report.md を確認してください。ISOはコピーされません。",
        L"空欄の場合は MinGW を使用",
        L"MinGW コンパイラ（約 250 MB、インストール不要）をダウンロードしますか？インストール終了時に削除されます。",
        {L"ゲーム（PS2 ISO）", L"コンパイラ（g++.exe、任意）", L"ゲームフォルダー"},
        {L"ゲームの ISO を選択してください。", L"", L"インストール先フォルダーを選択してください。"},
        {L"ディスクを読み込み中", L"コンパイラを準備中", L"解析して C++ を生成中", L"コンパイル中", L"リンクしてインストール中"}
    },
};
#define LANGS ((int)(sizeof languages / sizeof *languages))
static const Text *T = &languages[1];
