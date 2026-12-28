// UTF-8. Language codes persist in the setup INI.
typedef struct {
    const wchar_t *code,*name,*title,*language,*files,*browse,*keep,*log,*copy,*copied,
        *start,*play,*open,*ready,*running,*done,*failed,*quit_q,*longpath,*idle,*auto_cc,*download_q,
        *label[NF],*need[NF],*steps[5];
} Text;
static const Text languages[] = {
    {
        L"pt", L"Português (Brasil)", L"Instalação  ·  PS2Recomp Plus", L"Idioma", L"Arquivos e pastas", L"Procurar", L"Manter os arquivos de compilação (a próxima vez é mais rápida)", L"Registro", L"Copiar", L"Copiado", L"Instalar", L"Jogar", L"Abrir pasta", L"Pronto para instalar", L"Instalando…", L"Instalação concluída", L"Falha na instalação. Confira o registro.", L"Interromper a instalação e fechar?", L"Caminho muito longo.",
        L"Experimental: recompila o jogo da sua própria ISO neste computador. Nem todo jogo vai compilar ou rodar.\r\n\r\nSe algo falhar, veja logs\\report.md na pasta do jogo. A ISO não é copiada.",
        L"vazio: usa o MinGW",
        L"Baixar o compilador MinGW (cerca de 250 MB, não precisa de instalação)? Ele é guardado com os arquivos de compilação.",
        {L"Jogo  (ISO de PS2)", L"Compilador  (g++.exe, opcional)", L"Pasta do jogo"},
        {L"Escolha a ISO de um jogo.", L"", L"Escolha a pasta de instalação."},
        {L"Lendo o disco", L"Preparando o compilador", L"Mapeando e gerando o C++", L"Compilando", L"Ligando e instalando"}
    },
    {
        L"en", L"English", L"Setup  ·  PS2Recomp Plus", L"Language", L"Files and folders", L"Browse", L"Keep build files (the next run is faster)", L"Build log", L"Copy", L"Copied", L"Install", L"Play", L"Open folder", L"Ready to install", L"Installing…", L"Installation complete", L"Installation failed. Check the log.", L"Stop installation and close?", L"Path too long.",
        L"Experimental: recompiles the game from your own disc image on this computer. Not every game will build or run.\r\n\r\nWhen something fails, see logs\\report.md in the game folder. The ISO is not copied.",
        L"empty: MinGW will be used",
        L"Download the MinGW compiler (about 250 MB, needs no installing)? It is kept with the build files.",
        {L"Game  (PS2 ISO)", L"Compiler  (g++.exe, optional)", L"Game folder"},
        {L"Choose the disc image of a game.", L"", L"Choose the install folder."},
        {L"Reading the disc", L"Preparing the compiler", L"Mapping and generating the C++", L"Compiling", L"Linking and installing"}
    },
    {
        L"es", L"Español", L"Instalación  ·  PS2Recomp Plus", L"Idioma", L"Archivos y carpetas", L"Buscar", L"Conservar los archivos de compilación (la próxima vez es más rápida)", L"Registro", L"Copiar", L"Copiado", L"Instalar", L"Jugar", L"Abrir carpeta", L"Listo para instalar", L"Instalando…", L"Instalación completada", L"Error de instalación. Revisa el registro.", L"¿Detener la instalación y cerrar?", L"Ruta demasiado larga.",
        L"Experimental: recompila el juego desde tu propia ISO en este equipo. No todos los juegos compilan o funcionan.\r\n\r\nSi algo falla, mira logs\\report.md en la carpeta del juego. La ISO no se copia.",
        L"vacío: se usará MinGW",
        L"¿Descargar el compilador MinGW (unos 250 MB, no necesita instalación)? Se guarda con los archivos de compilación.",
        {L"Juego  (ISO de PS2)", L"Compilador  (g++.exe, opcional)", L"Carpeta del juego"},
        {L"Elige la ISO de un juego.", L"", L"Elige la carpeta de instalación."},
        {L"Leyendo el disco", L"Preparando el compilador", L"Analizando y generando el C++", L"Compilando", L"Ligando e instalando"}
    },
};
#define LANGS ((int)(sizeof languages / sizeof *languages))
static const Text *T = &languages[1];
