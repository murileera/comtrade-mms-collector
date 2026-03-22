/*
 * collector_bot.c
 *
 * COMTRADE via MMS File Services (libIEC61850)
 * - Polling: --interval SEG
 * - Manifest: evita baixar repetido (marca por remoteCfg)
 * - mkdir -p: cria subpastas automaticamente (mantém estrutura do IED)
 * - Settle time: NÃO baixa .dat até o tamanho estabilizar (2 ciclos)
 * - (Opcional) tenta baixar .hdr (se existir) sem falhar o ciclo
 *
 * Build:
 *   gcc -O2 -Wall -Wextra -o collector_bot collector_bot.c -liec61850 -lpthread
 *
 * Run (root directory):
 *   ./collector_bot --ip 192.168.1.10 --dir / --out "$HOME/comtrade-out" --interval 30
 *
 * Run (diretório específico):
 *   ./collector_bot --ip 192.168.1.10 --dir /COMTRADE --out "$HOME/comtrade-out" --interval 30 --hdr 1
 */

#include <libiec61850/iec61850_client.h>

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <unistd.h>   /* sleep */

/* ===================== util ===================== */

/* Retorna ponteiro para o "nome" dentro do path, sem alocar memória.
 * Ex: "/COMTRADE/ABC.dat" -> "ABC.dat"
 *     "ABC.dat" -> "ABC.dat"
 */
static const char* path_basename(const char* path)
{
    if (!path) return "";

    const char* lastSlash = strrchr(path, '/');
    if (lastSlash) return lastSlash + 1;

    return path;
}

/* Normaliza dir remoto:
 * - NULL/"" => root
 * - "/"     => root (NULL)
 * - "/COMTRADE" => "/COMTRADE"
 */
static const char* normalize_remote_dir(const char* remoteDir)
{
    if (!remoteDir) return NULL;
    if (remoteDir[0] == '\0') return NULL;

    /* ROOT: trate "/" como NULL (muitos IEDs esperam NULL para root) */
    if (strcmp(remoteDir, "/") == 0) return NULL;

    return remoteDir;
}

/* mkdir 1 nível */
static void ensure_outdir_exists(const char* outDir)
{
    if (!outDir || outDir[0] == '\0') {
        printf("Diretorio de saida invalido (outDir NULL/vazio)\n");
        return;
    }

    if (mkdir(outDir, 0775) == 0)
        return;

    if (errno == EEXIST)
        return;

    printf("Nao consegui criar diretorio de saida: %s (errno=%d)\n", outDir, errno);
}

/* mkdir -p para o pai de um arquivo (cria todos os diretórios intermediários) */
static int ensure_parent_dirs_for_file(const char* localPath)
{
    if (!localPath || localPath[0] == '\0')
        return -1;

    char tmp[2048];
    size_t len = strlen(localPath);

    if (len >= sizeof(tmp))
        return -2;

    strcpy(tmp, localPath);

    char* lastSlash = strrchr(tmp, '/');
    if (!lastSlash) return 0;
    if (lastSlash == tmp) return 0;

    *lastSlash = '\0'; /* tmp vira diretório pai */

    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            if (mkdir(tmp, 0775) != 0 && errno != EEXIST) {
                printf("Nao consegui criar dir: %s (errno=%d)\n", tmp, errno);
                return -3;
            }
            *p = '/';
        }
    }

    if (mkdir(tmp, 0775) != 0 && errno != EEXIST) {
        printf("Nao consegui criar dir: %s (errno=%d)\n", tmp, errno);
        return -4;
    }

    return 0;
}

/* ===================== MANIFEST ===================== */

typedef struct {
    char** items;
    int count;
    int capacity;
} Manifest;

static void manifest_init(Manifest* m)
{
    m->items = NULL;
    m->count = 0;
    m->capacity = 0;
}

static void manifest_free(Manifest* m)
{
    for (int i = 0; i < m->count; i++)
        free(m->items[i]);
    free(m->items);
    m->items = NULL;
    m->count = 0;
    m->capacity = 0;
}

static void manifest_add(Manifest* m, const char* key)
{
    if (!key) return;

    if (m->count == m->capacity) {
        int newCap = (m->capacity == 0) ? 128 : (m->capacity * 2);
        char** newItems = (char**) realloc(m->items, sizeof(char*) * newCap);
        if (!newItems) return;
        m->items = newItems;
        m->capacity = newCap;
    }

    m->items[m->count++] = strdup(key);
}

static int manifest_has(const Manifest* m, const char* key)
{
    if (!key) return 0;

    for (int i = 0; i < m->count; i++) {
        if (strcmp(m->items[i], key) == 0)
            return 1;
    }

    return 0;
}

static void build_manifest_path(char* out, size_t outSize, const char* outDir)
{
    size_t len = strlen(outDir);

    if (len > 0 && outDir[len - 1] == '/')
        snprintf(out, outSize, "%smanifest.txt", outDir);
    else
        snprintf(out, outSize, "%s/manifest.txt", outDir);
}

static void manifest_load(Manifest* m, const char* manifestPath)
{
    FILE* f = fopen(manifestPath, "r");
    if (!f) return;

    char line[2048];

    while (fgets(line, sizeof(line), f)) {
        size_t n = strlen(line);

        while (n > 0 && (line[n - 1] == '\n' || line[n - 1] == '\r')) {
            line[n - 1] = '\0';
            n--;
        }

        if (line[0] != '\0')
            manifest_add(m, line);
    }

    fclose(f);
}

static int manifest_append(const char* manifestPath, const char* key)
{
    FILE* f = fopen(manifestPath, "a");
    if (!f) return 1;

    fprintf(f, "%s\n", key);
    fclose(f);
    return 0;
}

/* ===================== settle cache (remoteDat -> lastSize) ===================== */

typedef struct {
    char** keys;
    uint32_t* sizes;
    int count;
    int capacity;
} SizeCache;

static void sizecache_init(SizeCache* c)
{
    c->keys = NULL;
    c->sizes = NULL;
    c->count = 0;
    c->capacity = 0;
}

static void sizecache_free(SizeCache* c)
{
    for (int i = 0; i < c->count; i++)
        free(c->keys[i]);
    free(c->keys);
    free(c->sizes);
    c->keys = NULL;
    c->sizes = NULL;
    c->count = 0;
    c->capacity = 0;
}

static int sizecache_find(const SizeCache* c, const char* key)
{
    for (int i = 0; i < c->count; i++) {
        if (strcmp(c->keys[i], key) == 0)
            return i;
    }
    return -1;
}

static void sizecache_set(SizeCache* c, const char* key, uint32_t size)
{
    if (!key) return;

    int idx = sizecache_find(c, key);
    if (idx >= 0) {
        c->sizes[idx] = size;
        return;
    }

    if (c->count == c->capacity) {
        int newCap = (c->capacity == 0) ? 128 : (c->capacity * 2);

        char** newKeys = (char**) realloc(c->keys, sizeof(char*) * newCap);
        uint32_t* newSizes = (uint32_t*) realloc(c->sizes, sizeof(uint32_t) * newCap);

        if (!newKeys || !newSizes) {
            return;
        }

        c->keys = newKeys;
        c->sizes = newSizes;
        c->capacity = newCap;
    }

    c->keys[c->count] = strdup(key);
    c->sizes[c->count] = size;
    c->count++;
}

static int sizecache_get(const SizeCache* c, const char* key, uint32_t* outSize)
{
    int idx = sizecache_find(c, key);
    if (idx < 0) return 0;
    *outSize = c->sizes[idx];
    return 1;
}

/* ===================== download ===================== */
static bool downloadHandler(void* parameter, uint8_t* buffer, uint32_t bytesRead)
{
    FILE* fp = (FILE*) parameter;

    if (bytesRead > 0) {
        size_t written = fwrite(buffer, 1, (size_t)bytesRead, fp);
        if (written != (size_t)bytesRead) {
            printf("Failed to write local file!\n");
            return false;
        }
    }

    return true;
}

static int download_remote_file(IedConnection con, const char* remotePath, const char* localPath)
{
    IedClientError error;

    ensure_parent_dirs_for_file(localPath);

    FILE* fp = fopen(localPath, "wb");
    if (!fp) {
        printf("Falha ao abrir local: %s (errno=%d)\n", localPath, errno);
        return 1;
    }

    IedConnection_getFile(con, &error, remotePath, downloadHandler, (void*) fp);

    fclose(fp);

    if (error != IED_ERROR_OK) {
        printf("Falha ao baixar remoto: %s (erro=%d)\n", remotePath, error);
        return 2;
    }

    return 0;
}

/* ===================== helpers ===================== */
static int ends_with(const char* s, const char* suffix)
{
    size_t sl = strlen(s);
    size_t su = strlen(suffix);

    if (sl < su) return 0;
    return strcmp(s + (sl - su), suffix) == 0;
}

static void make_ext_name(const char* baseName, const char* newExt, char* out, size_t outSize)
{
    strncpy(out, baseName, outSize - 1);
    out[outSize - 1] = '\0';

    char* dot = strrchr(out, '.');
    if (dot)
        strcpy(dot, newExt);
    else
        strncat(out, newExt, outSize - strlen(out) - 1);
}

/* remoteDir pode ser NULL (root), nesse caso remote path = name */
static void join_remote(char* out, size_t outSize, const char* remoteDirNormalized, const char* name)
{
    if (remoteDirNormalized && remoteDirNormalized[0] != '\0') {
        size_t len = strlen(remoteDirNormalized);

        if (remoteDirNormalized[len - 1] == '/')
            snprintf(out, outSize, "%s%s", remoteDirNormalized, name);
        else
            snprintf(out, outSize, "%s/%s", remoteDirNormalized, name);
    }
    else {
        snprintf(out, outSize, "%s", name);
    }
}

static void join_local(char* out, size_t outSize, const char* outDir, const char* name)
{
    size_t len = strlen(outDir);

    if (len > 0 && outDir[len - 1] == '/')
        snprintf(out, outSize, "%s%s", outDir, name);
    else
        snprintf(out, outSize, "%s/%s", outDir, name);
}

/* ===================== 1 ciclo ===================== */
static int list_and_collect_comtrade(IedConnection con,
                                     const char* remoteDir, /* original */
                                     const char* outDir,
                                     const char* manifestPath,
                                     Manifest* manifest,
                                     SizeCache* settleCache,
                                     int tryHdr)
{
    IedClientError error;

    const char* dirNorm = normalize_remote_dir(remoteDir);

    /* IMPORTANTE: root deve ser NULL (dirNorm == NULL) */
    LinkedList dirList = IedConnection_getFileDirectory(con, &error, (char*) dirNorm);

    if (error != IED_ERROR_OK || dirList == NULL) {
        printf("Erro ao listar diretorio remoto: %s (erro=%d)\n", remoteDir ? remoteDir : "(null)", error);
        return 1;
    }

    LinkedList e = LinkedList_getNext(dirList);

    while (e != NULL) {

        FileDirectoryEntry entry = (FileDirectoryEntry) e->data;
        const char* name = FileDirectoryEntry_getFileName(entry);

        if (name && (ends_with(name, ".cfg") || ends_with(name, ".CFG"))) {

            char remoteCfg[1024];
            char remoteDat[1024];
            char remoteHdr[1024];

            char localCfg[1024];
            char localDat[1024];
            char localHdr[1024];

            char datName[512];
            char hdrName[512];

            make_ext_name(name, ".dat", datName, sizeof(datName));
            make_ext_name(name, ".hdr", hdrName, sizeof(hdrName));

            /* Se o servidor retornar path absoluto, use diretamente */
            if (name[0] == '/') {
                snprintf(remoteCfg, sizeof(remoteCfg), "%s", name);
                make_ext_name(name, ".dat", remoteDat, sizeof(remoteDat));
                make_ext_name(name, ".hdr", remoteHdr, sizeof(remoteHdr));
            }
            else {
                join_remote(remoteCfg, sizeof(remoteCfg), dirNorm, name);
                join_remote(remoteDat, sizeof(remoteDat), dirNorm, datName);
                join_remote(remoteHdr, sizeof(remoteHdr), dirNorm, hdrName);
            }

            /* já baixou? */
            if (manifest_has(manifest, remoteCfg)) {
                e = LinkedList_getNext(e);
                continue;
            }

            /* --- SETTLE TIME: só baixa quando o DAT estiver com size estável --- */
            uint32_t datSizeNow = 0;
            int datFoundInThisList = 0;

            const char* remoteDatBase = path_basename(remoteDat);

            LinkedList scan = LinkedList_getNext(dirList);
            while (scan != NULL) {
                FileDirectoryEntry en2 = (FileDirectoryEntry) scan->data;
                const char* n2 = FileDirectoryEntry_getFileName(en2);

                if (n2) {
                    if (strcmp(n2, datName) == 0 ||
                        strcmp(n2, remoteDat) == 0 ||
                        strcmp(n2, remoteDatBase) == 0)
                    {
                        datSizeNow = FileDirectoryEntry_getFileSize(en2);
                        datFoundInThisList = 1;
                        break;
                    }
                }

                scan = LinkedList_getNext(scan);
            }

            if (!datFoundInThisList) {
                /* nao achou o .dat na listagem ainda */
                sizecache_set(settleCache, remoteDat, 0);
                e = LinkedList_getNext(e);
                continue;
            }

            uint32_t lastSize = 0;
            int hadLast = sizecache_get(settleCache, remoteDat, &lastSize);

            /* guarda o tamanho atual (pode ser 0 em alguns IEDs) */
            sizecache_set(settleCache, remoteDat, datSizeNow);

            /* settle = precisa de 2 ciclos com o MESMO tamanho (inclusive 0) */
            if (!hadLast || lastSize != datSizeNow) {
                e = LinkedList_getNext(e);
            continue;
            }


            /* --- estabilizou -> baixa --- */

            join_local(localCfg, sizeof(localCfg), outDir, name);
            join_local(localDat, sizeof(localDat), outDir, datName);
            join_local(localHdr, sizeof(localHdr), outDir, hdrName);

            printf("Baixando: %s -> %s\n", remoteCfg, localCfg);
            int rcCfg = download_remote_file(con, remoteCfg, localCfg);

            printf("Baixando: %s -> %s\n", remoteDat, localDat);
            int rcDat = download_remote_file(con, remoteDat, localDat);

            if (tryHdr) {
                printf("Tentando .hdr: %s -> %s\n", remoteHdr, localHdr);
                int rcHdr = download_remote_file(con, remoteHdr, localHdr);
                if (rcHdr != 0) {
                    printf("Sem .hdr (ou falha ao baixar) para %s\n", remoteHdr);
                }
            }

            if (rcCfg == 0 && rcDat == 0) {
                manifest_add(manifest, remoteCfg);
                manifest_append(manifestPath, remoteCfg);
                printf("OK, marcado no manifest: %s\n", remoteCfg);
            }
            else {
                printf("Nao marcou manifest (falha cfg/dat): %s\n", remoteCfg);
            }
        }

        e = LinkedList_getNext(e);
    }

    LinkedList_destroyDeep(dirList, (LinkedListValueDeleteFunction) FileDirectoryEntry_destroy);
    return 0;
}

/* ===================== CLI ===================== */
static void print_usage(const char* prog)
{
    printf("Uso:\n");
    printf("  %s --ip <IP> --dir <DIR_REMOTO> --out <DIR_LOCAL> [--port 102] [--interval SEG] [--hdr 1]\n", prog);
    printf("Exemplos:\n");
    printf("  %s --ip 192.168.1.10 --dir / --out $HOME/comtrade-out\n", prog);
    printf("  %s --ip 192.168.1.10 --dir /COMTRADE --out $HOME/comtrade-out --interval 10 --hdr 1\n", prog);
}

int main(int argc, char** argv)
{
    const char* ip = NULL;
    const char* remoteDir = NULL;
    const char* outDir = NULL;
    int port = 102;

    int intervalSec = 0; /* 0 = uma vez; >0 = polling */
    int tryHdr = 0;

    for (int i = 1; i < argc; i++) {

        if (strcmp(argv[i], "--ip") == 0 && (i + 1) < argc) {
            ip = argv[++i];
        }
        else if (strcmp(argv[i], "--dir") == 0 && (i + 1) < argc) {
            remoteDir = argv[++i];
        }
        else if (strcmp(argv[i], "--out") == 0 && (i + 1) < argc) {
            outDir = argv[++i];
        }
        else if (strcmp(argv[i], "--port") == 0 && (i + 1) < argc) {
            port = atoi(argv[++i]);
        }
        else if (strcmp(argv[i], "--interval") == 0 && (i + 1) < argc) {
            intervalSec = atoi(argv[++i]);
            if (intervalSec < 0) intervalSec = 0;
        }
        else if (strcmp(argv[i], "--hdr") == 0 && (i + 1) < argc) {
            tryHdr = atoi(argv[++i]) ? 1 : 0;
        }
        else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        }
        else {
            printf("Argumento desconhecido: %s\n", argv[i]);
            print_usage(argv[0]);
            return 1;
        }
    }

    if (!ip || !remoteDir || !outDir) {
        print_usage(argv[0]);
        return 1;
    }

    ensure_outdir_exists(outDir);

    char manifestPath[1024];
    build_manifest_path(manifestPath, sizeof(manifestPath), outDir);
    printf("Manifest: %s\n", manifestPath);

    Manifest manifest;
    manifest_init(&manifest);
    manifest_load(&manifest, manifestPath);
    printf("Manifest carregado: %d entradas\n", manifest.count);

    SizeCache settleCache;
    sizecache_init(&settleCache);

    IedClientError error;
    IedConnection con = NULL;

    while (1) {

        if (con == NULL) {
            con = IedConnection_create();
            IedConnection_connect(con, &error, ip, port);

            if (error != IED_ERROR_OK) {
                printf("Falha ao conectar em %s:%d (erro=%d)\n", ip, port, error);
                IedConnection_destroy(con);
                con = NULL;

                if (intervalSec > 0) {
                    printf("Tentando novamente em 5 s...\n");
                    sleep(5);
                    continue;
                }

                sizecache_free(&settleCache);
                manifest_free(&manifest);
                return 2;
            }

            printf("Conectado em %s:%d\n", ip, port);
            printf("Diretorio remoto: %s\n", remoteDir);
            printf("Saida local: %s\n\n", outDir);
        }

        int rc = list_and_collect_comtrade(con, remoteDir, outDir, manifestPath, &manifest, &settleCache, tryHdr);

        if (rc != 0) {
            printf("Ciclo falhou (listagem). Reconectando...\n");
            IedConnection_abort(con, &error);
            IedConnection_destroy(con);
            con = NULL;

            if (intervalSec > 0) {
                sleep(5);
                continue;
            }

            sizecache_free(&settleCache);
            manifest_free(&manifest);
            return 3;
        }

        if (intervalSec <= 0)
            break;

        printf("Dormindo %d s...\n\n", intervalSec);
        sleep((unsigned int)intervalSec);
    }

    if (con) {
        IedConnection_abort(con, &error);
        IedConnection_destroy(con);
    }

    sizecache_free(&settleCache);
    manifest_free(&manifest);

    printf("Finalizado.\n");
    return 0;
}