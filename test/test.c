/* Tous les tests de validité de CSON, en un seul fichier (Windows et Linux) :
 *     gcc -o test/test test/test.c
 *     ./test/test
 *   Windows : gcc de MSYS2 UCRT64 dans le PATH
 *   Linux / WSL : gcc
 *
 * Le programme est un LANCEUR (fin du fichier) : il recompile ce même fichier avec -DTESTS (avec
 * AddressSanitizer sous Linux), lance les tests et affiche le bilan. Tout est écrit dans un dossier
 * temporaire supprimé à la fin. Les tests propres à Linux affichent (skip) sous Windows.
 *
 * Pour ajouter un test : une fonction qui renvoie 0 si tout va bien (voir CHECK), et une ligne dans LIST.
 * Un test qui réussit doit avoir tout libéré : les blocs restants sont comptés.
 * Si un test plante ou se bloque, il est compté KO et le lanceur reprend au suivant.
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <limits.h>
#include <time.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <io.h>
#else
#include <unistd.h>
#endif

// Heure en millisecondes
static double now(void){
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6;
}

#ifdef TESTS
//////////////////////////////////////////// TESTS ////////////////////////////////////////////
// Affiche une ligne par test :  numéro <TAB> section <TAB> nom <TAB> OK|KO|SKIP <TAB> ms <TAB> détail

#include <locale.h>
#include <math.h>
#ifndef _WIN32
#include <fcntl.h>
#endif

//////////////////////////////////////////// mémoire surveillée ////////////////////////////////////////////
// malloc, calloc, realloc et free de cson.c (inclus plus bas) et des tests passent par ces versions. Elles peuvent :
//  - compter les blocs jamais libérés (fuites), même sous Windows où AddressSanitizer n'existe pas avec MinGW ;
//  - chercher un secret dans les blocs au moment où ils sont libérés ;
//  - faire échouer l'allocation numéro N (mémoire pleine).

#define HEADER 16   // la taille du bloc est rangée juste avant (16 : garde l'alignement de malloc)

static long memLive = 0;       // blocs alloués et pas encore libérés
static long memFailAt = -1;    // allocations à laisser passer avant une panne (-1 : aucune panne)
static int memFailed = 0;      // passe à 1 quand la panne a eu lieu
static int memAlwaysMove = 1;  // 1 : realloc déplace toujours le bloc. 0 : vrai realloc (tests de vitesse)
static int memDirty = 0;       // blocs libérés alors qu'ils contenaient encore le secret
static const void* secret = NULL;
static size_t secretSize = 0;

// Secret à chercher dans chaque bloc libéré
static void memWatch(const void* data, size_t size){
    secret = data;
    secretSize = size;
    memDirty = 0;
}

static int mustFail(void){
    if(memFailAt < 0){
        return 0;
    }
    if(memFailAt == 0){
        memFailed = 1;
        memFailAt = -1;   // une seule panne : les allocations suivantes marchent
        return 1;
    }
    memFailAt--;
    return 0;
}

static void checkSecret(const char* block, size_t size){
    if(secret == NULL){
        return;
    }
    for(size_t i = 0; i + secretSize <= size; i++){
        if(memcmp(block + i, secret, secretSize) == 0){
            memDirty++;
            return;
        }
    }
}

static void* newBlock(size_t size, int fill){
    char* raw = (char*)malloc(size + HEADER);
    if(raw == NULL){
        return NULL;
    }
    memcpy(raw, &size, sizeof(size));
    memset(raw + HEADER, fill, size);
    memLive++;
    return raw + HEADER;
}

static size_t blockSize(void* ptr){
    size_t size;
    memcpy(&size, (char*)ptr - HEADER, sizeof(size));
    return size;
}

static void* testMalloc(size_t size){
    return mustFail() ? NULL : newBlock(size, 0xA5);   // 0xA5 : un oubli d'initialisation se voit
}

static void* testCalloc(size_t count, size_t size){
    // Pas de panne pour 0 octet : la norme permet de renvoyer NULL, ce n'est pas une erreur
    return count * size > 0 && mustFail() ? NULL : newBlock(count * size, 0);
}

static void testFree(void* ptr){
    if(ptr == NULL){
        return;
    }
    size_t size = blockSize(ptr);
    checkSecret((char*)ptr, size);
    memset(ptr, 0xDD, size);   // un pointeur gardé après free ne lira plus rien de valable
    memLive--;
    free((char*)ptr - HEADER);
}

static void* testRealloc(void* ptr, size_t size){
    if(mustFail()){
        return NULL;
    }
    if(ptr == NULL){
        return newBlock(size, 0xA5);
    }
    if(!memAlwaysMove){
        char* raw = (char*)realloc((char*)ptr - HEADER, size + HEADER);
        if(raw == NULL){
            return NULL;
        }
        memcpy(raw, &size, sizeof(size));
        return raw + HEADER;
    }
    // Le pire cas, permis par la norme : le bloc est toujours déplacé
    void* moved = newBlock(size, 0xA5);
    if(moved != NULL){
        size_t old = blockSize(ptr);
        memcpy(moved, ptr, old < size ? old : size);
        testFree(ptr);
    }
    return moved;
}

#define malloc(size)        testMalloc(size)
#define calloc(count, size) testCalloc(count, size)
#define realloc(ptr, size)  testRealloc(ptr, size)
#define free(ptr)           testFree(ptr)

#include "../cson.c"

//////////////////////////////////////////// vérifications ////////////////////////////////////////////

#define SKIPPED 77
#define NOT_FOUND ((size_t)-1)
#define COUNT(list) (sizeof(list) / sizeof((list)[0]))

static char detail[600];   // cause du premier échec, affichée par le lanceur
static char note[300];     // précision donnée par explain avant l'échec

static void explain(const char* format, ...){
    va_list args;
    va_start(args, format);
    vsnprintf(note, sizeof(note), format, args);
    va_end(args);
}

static int fail(int line, const char* condition, const char* text){
    if(detail[0] == '\0'){
        snprintf(detail, sizeof(detail), "test.c:%d: %.150s%s%.120s%s%.200s", line, condition,
                 text[0] ? ", avec " : "", text, note[0] ? ", " : "", note);
    }
    return 1;
}

#define CHECK_TEXT(condition, text) do{ if(!(condition)) return fail(__LINE__, #condition, text); }while(0)
#define CHECK(condition) CHECK_TEXT(condition, "")

//////////////////////////////////////////// outils ////////////////////////////////////////////

static char* copyText(const char* text){
    char* copy = (char*)malloc(strlen(text) + 1);
    strcpy(copy, text);
    return copy;
}

// initCson modifie son texte : on lui donne une copie, effacée et libérée juste après
static JsonValue parse(const char* text){
    char* copy = copyText(text);
    size_t size = strlen(copy);
    JsonValue v = initCson(copy);
    stringToZero(copy, size);
    free(copy);
    return v;
}

static int accepted(const char* text){
    JsonValue v = parse(text);
    int ok = v.type != JSON_ERROR;
    freeValue(&v);
    return ok;
}

// Refusé, avec un message dans le JSON_ERROR
static int refused(const char* text){
    JsonValue v = parse(text);
    int ok = v.type == JSON_ERROR && v.value.string != NULL && v.value.string[0] != '\0';
    freeValue(&v);
    return ok;
}

// sprintfValue donne exactement expected
static int writes(JsonValue v, const char* expected){
    char* text = NULL;
    if(sprintfValue(&text, v) != 0){
        return 0;
    }
    int ok = strcmp(text, expected) == 0;
    if(!ok){
        explain("ecrit : %s", text);
    }
    free(text);
    return ok;
}

// text lu puis réécrit donne expected
static int rewrites(const char* text, const char* expected){
    JsonValue v = parse(text);
    int ok = v.type != JSON_ERROR && writes(v, expected);
    freeValue(&v);
    return ok;
}

// v écrit puis relu est égal à v
static int survives(JsonValue v){
    char* text = NULL;
    if(sprintfValue(&text, v) != 0){
        return 0;
    }
    JsonValue again = initCson(text);
    int ok = isEqualValue(v, again);
    free(text);
    freeValue(&again);
    return ok;
}

// text (contenu d'une string JSON) décodé donne expected, NULL = doit être refusé
static int decodes(const char* text, const char* expected){
    char* source = copyText(text);
    char* clear = NULL;
    int state = unescapeString(&clear, source);
    int ok;
    if(expected == NULL){
        ok = state == 1 && clear == NULL;
    }else{
        ok = state == 0 && clear != NULL && strcmp(clear, expected) == 0;
    }
    free(source);
    free(clear);
    return ok;
}

static JsonValue number(long long n){
    JsonValue v;
    newJsonNumber(&v, n);
    return v;
}

// Ajoute un entier à la fin de l'objet
static int addNumber(JsonValue obj, char* key, long long n){
    return addToObject(obj.value.object, key, number(n), obj.value.object->nbOfElement);
}

static JsonValue* get(JsonValue obj, char* key){
    return getValueFromObject(obj.value.object, key);
}

static int writeFile(const char* path, const void* data, size_t size){
    FILE* f = fopen(path, "wb");
    if(f == NULL){
        return 1;
    }
    size_t written = fwrite(data, 1, size, f);
    return fclose(f) != 0 || written != size;
}

static char* readFile(const char* path){
    FILE* f = fopen(path, "rb");
    if(f == NULL){
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    rewind(f);
    char* text = (char*)malloc((size_t)size + 1);
    text[fread(text, 1, (size_t)size, f)] = '\0';
    fclose(f);
    return text;
}

// Envoie stdout ou stderr dans capture.txt, jusqu'à captureEnd qui renvoie le texte (à libérer)
static int savedFd;
static void captureStart(FILE* stream){
    fflush(stream);
    savedFd = dup(fileno(stream));
    FILE* f = fopen("capture.txt", "wb");
    dup2(fileno(f), fileno(stream));
    fclose(f);
}
static char* captureEnd(FILE* stream){
    fflush(stream);
    dup2(savedFd, fileno(stream));
    close(savedFd);
    return readFile("capture.txt");
}

// Lit text (invalide) et vérifie que stderr contient expected
static int reports(const char* text, const char* expected){
    captureStart(stderr);
    int ok = refused(text);
    char* message = captureEnd(stderr);
    ok = ok && strstr(message, expected) != NULL;
    if(!ok){
        explain("stderr : %s", message);
    }
    free(message);
    return ok;
}

// Hasard reproductible : toujours la même suite
static unsigned int seed = 12345;
static unsigned int randomInt(unsigned int max){
    seed = seed * 1103515245u + 12345u;
    return (seed >> 16) % max;
}

static double seconds(double start){
    return (now() - start) / 1000;
}

static size_t sizeOf(JsonValue v){
    return v.type == JSON_OBJECT ? v.value.object->nbOfElement : v.type == JSON_ARRAY ? v.value.array->nbOfElement : 0;
}

static JsonValue childAt(JsonValue v, size_t i){
    return v.type == JSON_OBJECT ? v.value.object->listeOfPair[i].value : v.value.array->listeOfValue[i];
}

// Un document avec tous les types et de l'imbrication
#define SAMPLE "{\"nom\":\"Zo\xC3\xA9\",\"age\":25,\"taille\":1.78,\"dist\":1.5e8,\"actif\":true,\"mort\":false," \
               "\"fax\":null,\"notes\":[1,[2,3],{\"x\":\"y\"},[],{}],\"adr\":{\"ville\":\"Paris\",\"geo\":{\"lat\":48.85}}}"

//////////////////////////////////////////// GENERAL ////////////////////////////////////////////

static int testVersion(void){
    CHECK(VERSION_CSON >= 2.2);
    return 0;
}

static int testInitValue(void){
    for(int type = JSON_NULL; type <= JSON_ERROR; type++){
        JsonValue v = initJsonValue((JsonType)type);
        CHECK(v.type == (JsonType)type);
        CHECK(v.value.integer == 0);
        freeValue(&v);   // une valeur vide se libère sans planter
    }
    return 0;
}

static int testReadmeExample(void){
    const char* json = "{ \"nom\": \"CSON\" }";
    CHECK(writeFile("config.json", json, strlen(json)) == 0);
    JsonValue root = initCsonFromFile("config.json");
    CHECK(root.type == JSON_OBJECT);
    JsonValue* name = get(root, "nom");
    CHECK(name != NULL && name->type == JSON_STRING && strcmp(name->value.string, "CSON") == 0);
    freeValue(&root);
    return 0;
}

//////////////////////////////////////////// FILE ////////////////////////////////////////////

static int testReadFile(void){
    CHECK(writeFile("a.json", SAMPLE, strlen(SAMPLE)) == 0);
    JsonValue fromFile = initCsonFromFile("a.json");
    JsonValue fromText = parse(SAMPLE);
    CHECK(fromFile.type == JSON_OBJECT);
    CHECK(isEqualValue(fromFile, fromText));
    freeValue(&fromFile);
    freeValue(&fromText);
    return 0;
}

static int testMissingFile(void){
    JsonValue v = initCsonFromFile("absent.json");
    CHECK(v.type == JSON_ERROR && strcmp(v.value.string, "cannot open file") == 0);
    return 0;
}

static int testEmptyFile(void){
    CHECK(writeFile("vide.json", "", 0) == 0);
    CHECK(initCsonFromFile("vide.json").type == JSON_ERROR);
    CHECK(writeFile("vide.json", " \r\n\t", 4) == 0);
    CHECK(initCsonFromFile("vide.json").type == JSON_ERROR);
    return 0;
}

static int testFileBom(void){
    CHECK(writeFile("bom.json", "\xEF\xBB\xBF[1]", 6) == 0);
    JsonValue v = initCsonFromFile("bom.json");
    CHECK(writes(v, "[1]"));
    freeValue(&v);
    CHECK(writeFile("bom.json", "\xEF\xBB\xBF", 3) == 0);
    CHECK(initCsonFromFile("bom.json").type == JSON_ERROR);
    return 0;
}

static int testFileNul(void){
    CHECK(writeFile("nul.json", "[1]\0", 4) == 0);
    JsonValue v = initCsonFromFile("nul.json");
    CHECK(v.type == JSON_ERROR && strcmp(v.value.string, "NUL byte in file") == 0);
    CHECK(writeFile("nul.json", "[\"a\0b\"]", 7) == 0);
    CHECK(initCsonFromFile("nul.json").type == JSON_ERROR);
    return 0;
}

static int testCrlfFile(void){
    const char* json = "{\r\n  \"a\": [1,\r\n 2]\r\n}\r\n";
    CHECK(writeFile("crlf.json", json, strlen(json)) == 0);
    JsonValue v = initCsonFromFile("crlf.json");
    CHECK(writes(v, "{\n  \"a\": [1,2]\n}"));
    freeValue(&v);
    return 0;
}

static int testFolder(void){
    CHECK(initCsonFromFile(".").type == JSON_ERROR);
    return 0;
}

static int testNamedPipe(void){
#ifdef _WIN32
    return SKIPPED;
#else
    CHECK(mkfifo("tube", 0600) == 0);
    int fd = open("tube", O_RDWR);   // garde le tube ouvert : fopen ne bloque pas
    CHECK(fd >= 0 && write(fd, "[1]", 3) == 3);
    CHECK(initCsonFromFile("tube").type == JSON_ERROR);   // sa taille est illisible
    close(fd);
    return 0;
#endif
}

//////////////////////////////////////////// SYNTAX ////////////////////////////////////////////

static int testRootValues(void){
    const char* roots[] = {"null", "true", "false", "0", "-1.5", "1e3", "\"\"", "\"a\"", "[]", "{}"};
    for(size_t i = 0; i < COUNT(roots); i++){
        CHECK_TEXT(accepted(roots[i]), roots[i]);
    }
    return 0;
}

static int testWhitespace(void){
    CHECK(rewrites(" \t\r\n[ 1 ,\t2\r,\n\"a b\" ] \n", "[1,2,\"a b\"]"));
    CHECK(rewrites(" { \"a\" : { } , \"b\" : [ ] } ", "{\n  \"a\": {},\n  \"b\": []\n}"));
    CHECK(rewrites(" true ", "true"));
    CHECK(refused("[1\f]"));
    CHECK(refused("[1\v]"));
    CHECK(refused("[\xC2\xA0" "1]"));   // espace insécable
    return 0;
}

static int testWhitespaceInside(void){
    const char* bad[] = {"[1 2]", "[t rue]", "[nu ll]", "[- 1]", "[1 .5]", "[1. 5]", "[1 e5]", "[tr\nue]"};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(refused(bad[i]), bad[i]);
    }
    return 0;
}

static int testNullText(void){
    CHECK(initCson(NULL).type == JSON_ERROR);
    CHECK(refused(""));
    CHECK(refused("   "));
    return 0;
}

static int testExtraCommas(void){
    const char* bad[] = {"[1,]", "[,1]", "[,]", "[1,,2]", "{\"a\":1,}", "{,\"a\":1}", "{,}", "{\"a\":1,,\"b\":2}"};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(refused(bad[i]), bad[i]);
    }
    return 0;
}

static int testUnclosed(void){
    const char* bad[] = {"[", "[1", "[1,", "{", "{\"a\"", "{\"a\":", "{\"a\":1", "{\"a\":1,", "\"", "\"a", "\"a\\\"", "[\"a", "[[1]", "[1}", "{\"a\":1]", "]", "}"};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(refused(bad[i]), bad[i]);
    }
    return 0;
}

static int testAfterRoot(void){
    const char* bad[] = {"{}xyz", "[] []", "1 2", "null,", "{}}", "[]]", "\"a\"\"b\"", "truefalse"};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(refused(bad[i]), bad[i]);
    }
    return 0;
}

static int testObjectSyntax(void){
    const char* bad[] = {"{a:1}", "{'a':1}", "{1:1}", "{null:1}", "{\"a\"}", "{\"a\" 1}", "{\"a\"::1}", "{\"a\":1 \"b\":2}", "{\"a\",1}", "{[]:1}", "{\"a\":}", "[\"a\":1]"};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(refused(bad[i]), bad[i]);
    }
    return 0;
}

static int testLiterals(void){
    const char* bad[] = {"True", "FALSE", "Null", "nul", "tru", "nulll", "truee", "undefined", "NaN", "Infinity", "-Infinity", "nan", "inf"};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(refused(bad[i]), bad[i]);
    }
    return 0;
}

static int testComments(void){
    CHECK(refused("[1] // fin"));
    CHECK(refused("[/* un */1]"));
    CHECK(refused("# x\n[1]"));
    CHECK(refused("['a']"));
    return 0;
}

static int testDepth(void){
    char text[2 * 513 + 1];
    for(int depth = 512; depth <= 513; depth++){
        memset(text, '[', depth);
        memset(text + depth, ']', depth);
        text[2 * depth] = '\0';
        CHECK(depth == 512 ? accepted(text) : refused(text));
    }
    // 100 000 '[' : refusé sans déborder la pile
    char* deep = (char*)malloc(100001);
    memset(deep, '[', 100000);
    deep[100000] = '\0';
    CHECK(refused(deep));
    free(deep);
    return 0;
}

static int testDuplicateKeys(void){
    const char* bad[] = {"{\"a\":1,\"a\":2}", "{\"b\":1,\"a\":1,\"c\":1,\"a\":1}", "{\"\":1,\"\":2}", "{\"x\":{\"b\":1,\"b\":2}}", "[[{\"k\":[],\"k\":{}}]]"};
    for(size_t i = 0; i < COUNT(bad); i++){
        JsonValue v = parse(bad[i]);
        CHECK_TEXT(v.type == JSON_ERROR && strcmp(v.value.string, "duplicate key") == 0, bad[i]);
    }
    CHECK(accepted("{\"a\":{\"a\":1},\"A\":1,\"a \":1,\"aa\":1}"));
    return 0;
}

static int testErrorPosition(void){
    CHECK(reports("{\n  \"a\": 1,\n  \"b\": tru\n}", "line 3, column 11"));
    CHECK(reports("[1,]", "line 1, column 4"));
    CHECK(reports("\n\n\n@", "line 4, column 1"));
    CHECK(reports("", "line 1, column 1"));
    return 0;
}

//////////////////////////////////////////// NUMBERS ////////////////////////////////////////////

static int testIntegers(void){
    struct { const char* text; long long value; } good[] = {
        {"0", 0}, {"-0", 0}, {"7", 7}, {"-42", -42}, {"1000000", 1000000},
        {"9223372036854775807", LLONG_MAX}, {"-9223372036854775808", LLONG_MIN}
    };
    for(size_t i = 0; i < COUNT(good); i++){
        JsonValue v = parse(good[i].text);
        CHECK_TEXT(v.type == JSON_NUMBER && v.value.integer == good[i].value, good[i].text);
    }
    return 0;
}

static int testBigIntegers(void){
    const char* big[] = {"9223372036854775808", "-9223372036854775809", "123456789012345678901234567890"};
    for(size_t i = 0; i < COUNT(big); i++){
        JsonValue v = parse(big[i]);
        CHECK_TEXT(v.type == JSON_EXPONENTIAL && writes(v, big[i]), big[i]);
        freeValue(&v);
    }
    return 0;
}

static int testDecimals(void){
    struct { const char* text; double value; } good[] = {
        {"0.0", 0.0}, {"0.1", 0.1}, {"-1.5", -1.5}, {"3.14159265358979", 3.14159265358979}, {"0.000001", 0.000001},
        {"1.0", 1.0}, {"123456.789", 123456.789}, {"99999999999999.9", 99999999999999.9}
    };
    for(size_t i = 0; i < COUNT(good); i++){
        JsonValue v = parse(good[i].text);
        CHECK_TEXT(v.type == JSON_DECIMAL && v.value.decimal == good[i].value, good[i].text);
        CHECK(writes(v, good[i].text));
    }
    return 0;
}

static int testTextNumbers(void){
    const char* kept[] = {"1e10", "1E+10", "-2.5e-3", "0e0", "1e999", "0.12345678901234567890", "3.1415926535897932"};
    for(size_t i = 0; i < COUNT(kept); i++){
        JsonValue v = parse(kept[i]);
        CHECK_TEXT(v.type == JSON_EXPONENTIAL && strcmp(v.value.string, kept[i]) == 0 && writes(v, kept[i]), kept[i]);
        freeValue(&v);
    }
    return 0;
}

static int testBadNumbers(void){
    const char* bad[] = {"01", "-01", "00", "+1", "-", "--1", ".5", "-.5", "1.", "1.e5", "1e", "1e+", "1e1.5", "1e1e1", "1.2.3", "1-2", "0x10", "1_000", "1,5", "12a", "1f", "\xD9\xA1"};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(refused(bad[i]), bad[i]);
    }
    return 0;
}

static int testNumberLength(void){
    char text[65];
    memset(text, '7', 64);
    text[64] = '\0';
    CHECK(refused(text));
    text[63] = '\0';
    JsonValue v = parse(text);
    CHECK(v.type == JSON_EXPONENTIAL && strcmp(v.value.string, text) == 0);
    freeValue(&v);
    return 0;
}

// Écrit puis relu (par strtod si CSON le garde en texte) : la valeur doit être la même au bit près
static int sameAfterWriting(double d){
    JsonValue v;
    char* text = NULL;
    if(newJsonDecimal(&v, d) != 0 || sprintfValue(&text, v) != 0){
        return 0;
    }
    int ok = strtod(text, NULL) == d;
    JsonValue again = initCson(text);
    ok = ok && again.type != JSON_ERROR && (again.type != JSON_DECIMAL || again.value.decimal == d);
    if(!ok){
        explain("%.17g ecrit : %s", d, text);
    }
    free(text);
    freeValue(&again);
    return ok;
}

static int testDecimalLossless(void){
    double list[] = {0.0, 0.1, 0.1 + 0.2, 1.0 / 3.0, 1e15, 1e16, 9007199254740992.0, 1e22, 1e23, 1e300, 1.7976931348623157e308,
                     2.2250738585072014e-308, 4.9406564584124654e-324, 1e-7, 123456789.123456789, 5e-22};
    for(size_t i = 0; i < COUNT(list); i++){
        CHECK(sameAfterWriting(list[i]));
        CHECK(sameAfterWriting(-list[i]));
    }
    for(int i = 0; i < 20000; i++){
        double d = ldexp((double)randomInt(32768) * 32768.0 + (double)randomInt(32768), (int)randomInt(200) - 100);
        CHECK(sameAfterWriting(d));
    }
    return 0;
}

static int testLocale(void){
    const char* names[] = {"fr_FR.UTF-8", "fr_FR.utf8", "fr-FR", "French_France.1252", "de_DE.UTF-8"};
    char probe[8] = "";
    for(size_t i = 0; i < COUNT(names) && probe[1] != ','; i++){
        if(setlocale(LC_NUMERIC, names[i]) != NULL){
            snprintf(probe, sizeof(probe), "%.1f", 0.5);
        }
    }
    if(probe[1] != ','){
        return SKIPPED;   // aucune locale avec une virgule sur ce PC
    }
    CHECK(rewrites("[1.5,-0.25]", "[1.5,-0.25]"));
    JsonValue v;
    newJsonDecimal(&v, 0.1 + 0.2);
    CHECK(writes(v, "0.30000000000000004"));
    v = parse("2.25");
    CHECK(v.type == JSON_DECIMAL && v.value.decimal == 2.25);
    return 0;
}

//////////////////////////////////////////// STRINGS ////////////////////////////////////////////

static int testStringsKept(void){
    const char* kept[] = {"\"\"", "\" a  b \"", "\"a\\nb\"", "\"\\\"\"", "\"\\\\\"", "\"\\\\\\\"\"", "\"\\/\"", "\"\\u00e9\\uD83D\\uDE00\"", "\"{[,:]}\"", "\"\x7F\""};
    for(size_t i = 0; i < COUNT(kept); i++){
        CHECK_TEXT(rewrites(kept[i], kept[i]), kept[i]);
    }
    return 0;
}

static int testBadEscapes(void){
    const char* bad[] = {"\"\\a\"", "\"\\x41\"", "\"\\'\"", "\"\\ \"", "\"\\", "\"\\\"", "\"\\u\"", "\"\\u12\"", "\"\\u123\"", "\"\\u12G4\"", "\"\\U0041\""};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(refused(bad[i]), bad[i]);
    }
    return 0;
}

static int testControlChars(void){
    for(int c = 1; c < 0x20; c++){
        char text[] = "[\"a?b\"]";
        text[3] = (char)c;
        CHECK(refused(text));
        char key[] = "{\"?\":1}";
        key[2] = (char)c;
        CHECK(refused(key));
    }
    return 0;
}

static int testValidUtf8(void){
    // premiers et derniers caractères de chaque longueur
    const char* good[] = {"\"\xC2\x80\"", "\"\xDF\xBF\"", "\"\xE0\xA0\x80\"", "\"\xED\x9F\xBF\"", "\"\xEE\x80\x80\"", "\"\xEF\xBF\xBF\"",
                          "\"\xF0\x90\x80\x80\"", "\"\xF4\x8F\xBF\xBF\"", "{\"cl\xC3\xA9\":\"\xE2\x82\xAC\"}"};
    for(size_t i = 0; i < COUNT(good); i++){
        CHECK_TEXT(accepted(good[i]), good[i]);
    }
    return 0;
}

static int testInvalidUtf8(void){
    const char* bad[] = {"\"\x80\"", "\"\xBF\"", "\"\xC0\x80\"", "\"\xC1\xBF\"", "\"\xC3\"", "\"\xC3(\"", "\"\xE2\x82\"", "\"\xE2(\xAC\"",
                         "\"\xE0\x9F\xBF\"", "\"\xED\xA0\x80\"", "\"\xF0\x8F\xBF\xBF\"", "\"\xF4\x90\x80\x80\"", "\"\xF5\x80\x80\x80\"",
                         "\"\xFE\"", "\"\xFF\"", "\"\xF0\x9F\x98", "{\"\xE9\":1}"};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(refused(bad[i]), bad[i]);
    }
    return 0;
}

static int testUnescape(void){
    CHECK(decodes("", ""));
    CHECK(decodes("abc", "abc"));
    CHECK(decodes("\\\"\\\\\\/\\b\\f\\n\\r\\t", "\"\\/\b\f\n\r\t"));
    CHECK(decodes("a\\\\nb", "a\\nb"));
    return 0;
}

static int testUnescapeUnicode(void){
    CHECK(decodes("\\u0041\\u007f", "A\x7F"));
    CHECK(decodes("\\u0080\\u00e9\\u07FF", "\xC2\x80\xC3\xA9\xDF\xBF"));
    CHECK(decodes("\\u0800\\u20AC\\uffff", "\xE0\xA0\x80\xE2\x82\xAC\xEF\xBF\xBF"));
    CHECK(decodes("\\ud800\\udc00\\ud83d\\ude00\\uDBFF\\uDFFF", "\xF0\x90\x80\x80\xF0\x9F\x98\x80\xF4\x8F\xBF\xBF"));
    CHECK(decodes("caf\xC3\xA9", "caf\xC3\xA9"));
    return 0;
}

static int testUnescapeRefused(void){
    const char* bad[] = {"\\", "a\\", "\\x", "\\u", "\\u12", "\\u12G4", "\\u0000", "a\\u0000b", "\\ud83d", "\\ud83dx", "\\ud83d\\", "\\ud83d\\u",
                         "\\ud83d\\ude0", "\\ud83d\\u0041", "\\ud83d\\ud83d", "\\ude00", "\\ude00\\ud83d"};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(decodes(bad[i], NULL), bad[i]);
    }
    char* dest = NULL;
    CHECK(unescapeString(&dest, NULL) == 1 && dest == NULL);
    char* full = "x";
    CHECK(unescapeString(&full, "a") == 1 && strcmp(full, "x") == 0);
    return 0;
}

static int testEscapeAllBytes(void){
    // tous les caractères ASCII, échappés, relus, puis décodés
    char text[128];
    for(int i = 1; i < 128; i++){
        text[i - 1] = (char)i;
    }
    text[127] = '\0';
    JsonValue v;
    CHECK(newJsonString(&v, text) == 0);
    CHECK(survives(v));
    CHECK(decodes(v.value.string, text));
    freeValue(&v);
    return 0;
}

//////////////////////////////////////////// CREATE ////////////////////////////////////////////

static int testNewValues(void){
    JsonValue v;
    CHECK(newJsonNull(&v) == 0 && v.type == JSON_NULL);
    CHECK(newJsonBool(&v, 1) == 0 && v.type == JSON_BOOL && v.value.integer == 1);
    CHECK(newJsonBool(&v, 0) == 0 && v.value.integer == 0);
    CHECK(newJsonNumber(&v, LLONG_MIN) == 0 && v.type == JSON_NUMBER && v.value.integer == LLONG_MIN);
    CHECK(newJsonDecimal(&v, 1.5) == 0 && v.type == JSON_DECIMAL && v.value.decimal == 1.5);
    CHECK(newJsonObject(&v) == 0 && v.type == JSON_OBJECT && v.value.object->nbOfElement == 0);
    freeValue(&v);
    CHECK(newJsonArray(&v) == 0 && v.type == JSON_ARRAY && v.value.array->nbOfElement == 0);
    freeValue(&v);
    return 0;
}

static int testNewString(void){
    JsonValue v;
    CHECK(newJsonString(&v, "p\"s\\s\n\x01") == 0);
    CHECK(v.type == JSON_STRING && strcmp(v.value.string, "p\\\"s\\\\s\\n\\u0001") == 0);
    CHECK(decodes(v.value.string, "p\"s\\s\n\x01"));
    freeValue(&v);
    CHECK(newJsonString(&v, "") == 0 && writes(v, "\"\""));
    freeValue(&v);
    CHECK(newJsonString(&v, NULL) == 1 && v.type == JSON_ERROR);
    return 0;
}

static int testNewBoolRefused(void){
    JsonValue v;
    CHECK(newJsonBool(&v, 2) == 1 && v.type == JSON_ERROR);
    CHECK(newJsonBool(&v, -1) == 1 && v.type == JSON_ERROR);
    return 0;
}

static int testNewDecimalRefused(void){
    JsonValue v;
    double bad[] = {NAN, INFINITY, -INFINITY};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK(newJsonDecimal(&v, bad[i]) == 1 && v.type == JSON_ERROR);
    }
    return 0;
}

static int testNewExponential(void){
    JsonValue v;
    char* good[] = {"1e10", "-2.5E-3", "0", "12.50"};
    for(size_t i = 0; i < COUNT(good); i++){
        CHECK_TEXT(newJsonExponencial(&v, good[i]) == 0 && v.type == JSON_EXPONENTIAL && writes(v, good[i]), good[i]);
        freeValue(&v);
    }
    char* bad[] = {"", "abc", "1e", "01", "12abc", " 1", "1 ", "1,2", "NaN", "\"1\""};
    for(size_t i = 0; i < COUNT(bad); i++){
        CHECK_TEXT(newJsonExponencial(&v, bad[i]) == 1 && v.type == JSON_ERROR, bad[i]);
    }
    CHECK(newJsonExponencial(&v, NULL) == 1 && v.type == JSON_ERROR);
    return 0;
}

static int testNewNullDest(void){
    CHECK(newJsonObject(NULL) == 1 && newJsonArray(NULL) == 1 && newJsonString(NULL, "a") == 1 && newJsonNull(NULL) == 1);
    CHECK(newJsonBool(NULL, 1) == 1 && newJsonNumber(NULL, 1) == 1 && newJsonDecimal(NULL, 1) == 1 && newJsonExponencial(NULL, "1") == 1);
    return 0;
}

//////////////////////////////////////////// OBJECT ////////////////////////////////////////////

static int testObjectAdd(void){
    JsonValue o;
    newJsonObject(&o);
    CHECK(addToObject(o.value.object, "b", number(2), 0) == 0);
    CHECK(addToObject(o.value.object, "a", number(1), 0) == 0);
    CHECK(addToObject(o.value.object, "d", number(4), 2) == 0);
    CHECK(addToObject(o.value.object, "c", number(3), 2) == 0);
    CHECK(writes(o, "{\n  \"a\": 1,\n  \"b\": 2,\n  \"c\": 3,\n  \"d\": 4\n}"));
    freeValue(&o);
    return 0;
}

static int testObjectAddRefused(void){
    JsonValue o = parse("{\"a\":1}");
    CHECK(addToObject(o.value.object, "a", number(2), 0) == 1);
    CHECK(addToObject(o.value.object, "b", number(2), 2) == 1);
    CHECK(addToObject(o.value.object, NULL, number(2), 0) == 1);
    CHECK(addToObject(NULL, "b", number(2), 0) == 1);
    CHECK(writes(o, "{\n  \"a\": 1\n}"));
    freeValue(&o);
    return 0;
}

static int testObjectAddCopies(void){
    JsonValue o, child;
    newJsonObject(&o);
    newJsonArray(&child);
    CHECK(addToObject(o.value.object, "x", child, 0) == 0);
    addToArray(child.value.array, number(1), 0);
    CHECK(get(o, "x")->value.array != child.value.array);
    freeValue(&child);
    CHECK(writes(o, "{\n  \"x\": []\n}"));
    CHECK(addToObject(o.value.object, "moi", o, 1) == 0);   // un objet ajouté dans lui-même : c'est une copie
    CHECK(writes(o, "{\n  \"x\": [],\n  \"moi\": {\n    \"x\": []\n  }\n}"));
    freeValue(&o);
    return 0;
}

static int testObjectSearch(void){
    JsonValue o = parse("{\"zebre\":0,\"\":1,\"abc\":2,\"ab\":3,\"\xC3\xA9t\xC3\xA9\":4,\"B\":5}");
    char* keys[] = {"zebre", "", "abc", "ab", "\xC3\xA9t\xC3\xA9", "B"};
    for(size_t i = 0; i < COUNT(keys); i++){
        CHECK_TEXT(getIndexFromObjectWithKey(o.value.object, keys[i]) == i, keys[i]);
        CHECK(get(o, keys[i]) == &o.value.object->listeOfPair[i].value);
    }
    char* missing[] = {"a", "abcd", "b", "zebr", "zzz", " "};
    for(size_t i = 0; i < COUNT(missing); i++){
        CHECK_TEXT(getIndexFromObjectWithKey(o.value.object, missing[i]) == NOT_FOUND && get(o, missing[i]) == NULL, missing[i]);
    }
    CHECK(getValueFromObject(NULL, "a") == NULL && getValueFromObject(o.value.object, NULL) == NULL);
    freeValue(&o);
    return 0;
}

static int testObjectEscapedKeys(void){
    JsonValue o;
    newJsonObject(&o);
    CHECK(addNumber(o, "k\"\\\n", 1) == 0);
    CHECK(addNumber(o, "k\"\\\n", 2) == 1);
    CHECK(get(o, "k\"\\\n") != NULL && get(o, "k\"\\\n")->value.integer == 1);
    CHECK(writes(o, "{\n  \"k\\\"\\\\\\n\": 1\n}"));
    CHECK(survives(o));
    freeValue(&o);
    return 0;
}

static int testObjectRemove(void){
    JsonValue o = parse("{\"a\":1,\"b\":{\"x\":[1]},\"c\":3}");
    CHECK(removeFromObject(o.value.object, 1) == 0);
    CHECK(get(o, "b") == NULL && get(o, "a")->value.integer == 1 && get(o, "c")->value.integer == 3);
    CHECK(removeFromObject(o.value.object, 2) == 1 && removeFromObject(NULL, 0) == 1);
    CHECK(removeFromObject(o.value.object, 1) == 0 && removeFromObject(o.value.object, 0) == 0);
    CHECK(writes(o, "{}"));
    CHECK(removeFromObject(o.value.object, 0) == 1);
    CHECK(addNumber(o, "a", 9) == 0 && get(o, "a")->value.integer == 9);   // réutilisable une fois vide
    freeValue(&o);
    return 0;
}

static int testObjectModify(void){
    JsonValue o = parse("{\"a\":1,\"b\":2,\"c\":3}");
    JsonPair p = {"zz", number(20)};
    CHECK(modifyObject(o.value.object, p, 1) == 0);
    CHECK(get(o, "b") == NULL && get(o, "zz")->value.integer == 20 && getIndexFromObjectWithKey(o.value.object, "zz") == 1);
    p.key = "a";
    p.value = number(10);
    CHECK(modifyObject(o.value.object, p, 0) == 0 && get(o, "a")->value.integer == 10);   // même clé, nouvelle valeur
    CHECK(get(o, "c")->value.integer == 3);
    freeValue(&o);
    return 0;
}

static int testObjectModifyRefused(void){
    JsonValue o = parse("{\"a\":1,\"b\":2}");
    JsonPair p = {"a", number(5)};
    CHECK(modifyObject(o.value.object, p, 1) == 1);
    CHECK(modifyObject(o.value.object, p, 2) == 1);
    CHECK(modifyObject(NULL, p, 0) == 1);
    p.key = NULL;
    CHECK(modifyObject(o.value.object, p, 0) == 1);
    CHECK(writes(o, "{\n  \"a\": 1,\n  \"b\": 2\n}"));
    CHECK(get(o, "a") != NULL && get(o, "b") != NULL);
    freeValue(&o);
    return 0;
}

static int testObjectByValue(void){
    JsonValue o = parse("{\"a\":1,\"b\":\"x\",\"c\":[1,2],\"d\":1}");
    JsonValue target = parse("[1,2]");
    CHECK(getIndexFromObjectWithValue(o.value.object, target) == 2);
    CHECK(getIndexFromObjectWithValue(o.value.object, number(1)) == 0);
    CHECK(getIndexFromObjectWithValue(o.value.object, number(7)) == NOT_FOUND);
    CHECK(getIndexFromObjectWithValue(NULL, number(1)) == NOT_FOUND);
    freeValue(&target);
    freeValue(&o);
    return 0;
}

// 20 000 opérations au hasard, comparées à une simple liste
static int testObjectRandom(void){
    enum { MAX = 60 };
    int keys[MAX], values[MAX];
    size_t size = 0;
    char key[16];
    JsonValue o;
    newJsonObject(&o);
    for(int step = 0; step < 20000; step++){
        int id = (int)randomInt(80);
        sprintf(key, "k%d", id);
        size_t known = NOT_FOUND;
        for(size_t i = 0; i < size; i++){
            if(keys[i] == id){
                known = i;
            }
        }
        CHECK(getIndexFromObjectWithKey(o.value.object, key) == known);

        unsigned int action = randomInt(3);
        if(action == 0 && size < MAX){
            size_t index = randomInt((unsigned int)size + 1);
            CHECK(addToObject(o.value.object, key, number(step), index) == (known != NOT_FOUND));
            if(known == NOT_FOUND){
                memmove(&keys[index + 1], &keys[index], (size - index) * sizeof(int));
                memmove(&values[index + 1], &values[index], (size - index) * sizeof(int));
                keys[index] = id;
                values[index] = step;
                size++;
            }
        }else if(action == 1 && size > 0){
            size_t index = randomInt((unsigned int)size);
            CHECK(removeFromObject(o.value.object, index) == 0);
            size--;
            memmove(&keys[index], &keys[index + 1], (size - index) * sizeof(int));
            memmove(&values[index], &values[index + 1], (size - index) * sizeof(int));
        }else if(action == 2 && size > 0){
            size_t index = randomInt((unsigned int)size);
            JsonPair p = {key, number(step)};
            int refusedKey = known != NOT_FOUND && known != index;
            CHECK(modifyObject(o.value.object, p, index) == refusedKey);
            if(!refusedKey){
                keys[index] = id;
                values[index] = step;
            }
        }
        CHECK(o.value.object->nbOfElement == size);
        for(size_t i = 0; i < size; i++){
            CHECK(atoi(o.value.object->listeOfPair[i].key + 1) == keys[i]);
            CHECK(o.value.object->listeOfPair[i].value.value.integer == values[i]);
        }
    }
    freeValue(&o);
    return 0;
}

//////////////////////////////////////////// ARRAY ////////////////////////////////////////////

static int testArrayAdd(void){
    JsonValue a;
    newJsonArray(&a);
    CHECK(addToArray(a.value.array, number(3), 0) == 0);
    CHECK(addToArray(a.value.array, number(1), 0) == 0);
    CHECK(addToArray(a.value.array, number(2), 1) == 0);
    CHECK(addToArray(a.value.array, number(4), 3) == 0);
    CHECK(writes(a, "[1,2,3,4]"));
    CHECK(addToArray(a.value.array, number(9), 5) == 1 && addToArray(NULL, number(9), 0) == 1);
    CHECK(addToArray(a.value.array, a, 0) == 0);
    CHECK(writes(a, "[[1,2,3,4],1,2,3,4]"));
    freeValue(&a);
    return 0;
}

static int testArrayRemove(void){
    JsonValue a = parse("[1,\"b\",[3],{\"d\":4}]");
    CHECK(removeFromArray(a.value.array, 1) == 0 && removeFromArray(a.value.array, 0) == 0);
    CHECK(writes(a, "[[3],{\n  \"d\": 4\n}]"));
    CHECK(removeFromArray(a.value.array, 2) == 1 && removeFromArray(NULL, 0) == 1);
    CHECK(removeFromArray(a.value.array, 0) == 0 && removeFromArray(a.value.array, 0) == 0);
    CHECK(writes(a, "[]"));
    CHECK(removeFromArray(a.value.array, 0) == 1);
    CHECK(addToArray(a.value.array, number(1), 0) == 0);
    freeValue(&a);
    return 0;
}

static int testArrayModify(void){
    JsonValue a = parse("[1,[2,[5]],3]");
    CHECK(modifyArray(a.value.array, number(10), 0) == 0);
    // remplacer une valeur par son propre enfant : la copie doit être faite avant la libération
    CHECK(modifyArray(a.value.array, a.value.array->listeOfValue[1].value.array->listeOfValue[1], 1) == 0);
    CHECK(writes(a, "[10,[5],3]"));
    CHECK(modifyArray(a.value.array, number(0), 3) == 1 && modifyArray(NULL, number(0), 0) == 1);
    freeValue(&a);
    return 0;
}

static int testArraySearch(void){
    JsonValue a = parse("[1,1.0,\"1\",null,{\"a\":[]},1]");
    JsonValue target = parse("{\"a\":[]}");
    CHECK(getIndexFromArray(a.value.array, number(1)) == 0);
    CHECK(getIndexFromArray(a.value.array, initJsonValue(JSON_NULL)) == 3);
    CHECK(getIndexFromArray(a.value.array, target) == 4);
    CHECK(getIndexFromArray(a.value.array, number(2)) == NOT_FOUND);
    CHECK(getIndexFromArray(NULL, number(1)) == NOT_FOUND);
    freeValue(&target);
    freeValue(&a);
    return 0;
}

//////////////////////////////////////////// PARENT ////////////////////////////////////////////

// Vérifie parent et clé de tous les enfants, à tous les niveaux
static int linksOk(JsonValue v){
    for(size_t i = 0; i < sizeOf(v); i++){
        JsonValue child = childAt(v, i);
        JsonValue parent = getParent(child);
        char* key = getKey(child);
        if(child.type != JSON_OBJECT && child.type != JSON_ARRAY){
            if(parent.type != JSON_NULL || key != NULL){
                return 0;
            }
            continue;
        }
        if(parent.type != v.type || (v.type == JSON_OBJECT ? parent.value.object != v.value.object : parent.value.array != v.value.array)){
            return 0;
        }
        if(key != (v.type == JSON_OBJECT ? v.value.object->listeOfPair[i].key : NULL) || !linksOk(child)){
            return 0;
        }
    }
    return 1;
}

static int isRoot(JsonValue v){
    return getParent(v).type == JSON_NULL && getKey(v) == NULL;
}

static int testParentRead(void){
    JsonValue v = parse(SAMPLE);
    CHECK(isRoot(v) && linksOk(v));
    CHECK(strcmp(getKey(*get(v, "adr")), "adr") == 0);
    freeValue(&v);
    // plus de 10 éléments : les listes sont agrandies pendant la lecture
    v = parse("[[],[],[],[],[],[],[],[],[],[],[],{\"a\":{},\"b\":{},\"c\":{},\"d\":{},\"e\":{},\"f\":{},\"g\":{},\"h\":{},\"i\":{},\"j\":{},\"k\":{},\"l\":{}}]");
    CHECK(isRoot(v) && linksOk(v));
    freeValue(&v);
    return 0;
}

static int testParentChanges(void){
    JsonValue o, child = parse("{\"in\":[{}]}");
    newJsonObject(&o);
    char key[16];
    for(int i = 0; i < 50; i++){
        sprintf(key, "k%d", i);
        CHECK(addToObject(o.value.object, key, child, 0) == 0);
    }
    JsonPair p = {"neuf", child};
    CHECK(modifyObject(o.value.object, p, 10) == 0);
    CHECK(removeFromObject(o.value.object, 5) == 0);
    JsonValue in = *get(*get(o, "neuf"), "in");
    CHECK(addToArray(in.value.array, child, 0) == 0 && modifyArray(in.value.array, child, 1) == 0);
    CHECK(isRoot(o) && linksOk(o));
    CHECK(isRoot(child) && linksOk(child));
    freeValue(&child);
    freeValue(&o);
    return 0;
}

static int testParentCopy(void){
    JsonValue v = parse(SAMPLE), copy;
    CHECK(cpyValue(&copy, &v) == 0);
    CHECK(isRoot(copy) && linksOk(copy) && linksOk(v));
    freeValue(&copy);
    CHECK(cpyValue(&copy, get(v, "adr")) == 0);
    CHECK(isRoot(copy) && linksOk(copy));
    freeValue(&copy);
    freeValue(&v);
    return 0;
}

//////////////////////////////////////////// COMPARE AND COPY ////////////////////////////////////////////

static int equalTexts(const char* text1, const char* text2){
    JsonValue a = parse(text1), b = parse(text2);
    int result = isEqualValue(a, b);
    if(result != isEqualValue(b, a)){
        result = -1;   // doit être symétrique
    }
    freeValue(&a);
    freeValue(&b);
    return result;
}

static int testEqual(void){
    CHECK(equalTexts(SAMPLE, " " SAMPLE "\n") == 1);
    CHECK(equalTexts("[]", "[ ]") == 1 && equalTexts("{}", "{ }") == 1 && equalTexts("null", "null") == 1);
    CHECK(equalTexts("1.50", "1.5") == 1);
    return 0;
}

static int testNotEqual(void){
    const char* pairs[][2] = {
        {"1", "1.0"}, {"1", "2"}, {"1", "true"}, {"0", "null"}, {"true", "false"}, {"[]", "{}"}, {"\"1\"", "1"},
        {"\"\\u0041\"", "\"A\""}, {"1e2", "1E2"}, {"[1,2]", "[2,1]"}, {"[1]", "[1,1]"}, {"{\"a\":1,\"b\":2}", "{\"b\":2,\"a\":1}"},
        {"{\"a\":1}", "{\"b\":1}"}, {"{\"a\":[{\"b\":1}]}", "{\"a\":[{\"b\":2}]}"}, {"\"a\"", "\"ab\""}
    };
    for(size_t i = 0; i < COUNT(pairs); i++){
        CHECK_TEXT(equalTexts(pairs[i][0], pairs[i][1]) == 0, pairs[i][0]);
    }
    JsonValue error = initJsonValue(JSON_ERROR);
    CHECK(isEqualValue(error, error) == 0);
    CHECK(isEqualObject(NULL, NULL) == 0 && isEqualArray(NULL, NULL) == 0);
    return 0;
}

static int testCopy(void){
    JsonValue v = parse(SAMPLE), copy;
    CHECK(cpyValue(&copy, &v) == 0 && isEqualValue(copy, v));
    CHECK(removeFromObject(v.value.object, 0) == 0);
    CHECK(get(copy, "nom") != NULL && !isEqualValue(copy, v));
    freeValue(&v);
    CHECK(survives(copy));
    CHECK(get(copy, "adr") != NULL && addNumber(copy, "adr", 1) == 1 && addNumber(copy, "neuf", 1) == 0);
    freeValue(&copy);
    return 0;
}

static int testCopyOver(void){
    JsonValue a = parse("{\"vieux\":[1,2,3],\"x\":1}"), b = parse("{\"n\":{}}"), empty = parse("{}");
    CHECK(cpyObject(a.value.object, b.value.object) == 0 && isEqualValue(a, b) && linksOk(a) && get(a, "vieux") == NULL);
    CHECK(cpyObject(a.value.object, empty.value.object) == 0 && writes(a, "{}") && addNumber(a, "n", 1) == 0);
    freeValue(&a);
    freeValue(&b);
    freeValue(&empty);
    a = parse("[1]");
    b = parse("[[2],\"3\",{}]");
    CHECK(cpyArray(a.value.array, b.value.array) == 0 && isEqualValue(a, b) && linksOk(a));
    freeValue(&a);
    freeValue(&b);
    return 0;
}

static int testCopyRefused(void){
    JsonValue v = parse("{\"a\":[]}"), dest;
    CHECK(cpyValue(&v, &v) == 1 && cpyValue(NULL, &v) == 1 && cpyValue(&dest, NULL) == 1);
    CHECK(cpyObject(v.value.object, v.value.object) == 1 && cpyObject(NULL, v.value.object) == 1 && cpyObject(v.value.object, NULL) == 1);
    JsonArray* ary = get(v, "a")->value.array;
    CHECK(cpyArray(ary, ary) == 1 && cpyArray(NULL, ary) == 1 && cpyArray(ary, NULL) == 1);
    CHECK(writes(v, "{\n  \"a\": []\n}"));
    freeValue(&v);
    return 0;
}

//////////////////////////////////////////// WRITE ////////////////////////////////////////////

#define SAMPLE_WRITTEN "{\n  \"nom\": \"Zo\xC3\xA9\",\n  \"age\": 25,\n  \"taille\": 1.78,\n  \"dist\": 1.5e8,\n  \"actif\": true,\n  \"mort\": false,\n" \
                       "  \"fax\": null,\n  \"notes\": [1,[2,3],{\n    \"x\": \"y\"\n  },[],{}],\n  \"adr\": {\n    \"ville\": \"Paris\",\n" \
                       "    \"geo\": {\n      \"lat\": 48.85\n    }\n  }\n}"

static int testSprintf(void){
    CHECK(rewrites(SAMPLE, SAMPLE_WRITTEN));
    CHECK(rewrites(SAMPLE_WRITTEN, SAMPLE_WRITTEN));
    return 0;
}

static int testFprintf(void){
    JsonValue v = parse(SAMPLE);
    FILE* f = fopen("sortie.json", "wb");
    CHECK(f != NULL && fprintfValue(f, v) == 0 && fclose(f) == 0);
    char* text = readFile("sortie.json");
    CHECK(strcmp(text, SAMPLE_WRITTEN) == 0);
    free(text);
    JsonValue again = initCsonFromFile("sortie.json");
    CHECK(isEqualValue(v, again));
    freeValue(&again);
    freeValue(&v);
    return 0;
}

static int testPrintf(void){
    JsonValue v = parse("[1,\"a\",{}]");
    captureStart(stdout);
    printfValue(v);
    char* text = captureEnd(stdout);
    CHECK(strcmp(text, "[1,\"a\",{}]") == 0);
    free(text);
    freeValue(&v);
    return 0;
}

static int testWriteError(void){
    CHECK(writeFile("lecture.json", "[]", 2) == 0);
    FILE* f = fopen("lecture.json", "rb");   // ouvert en lecture seule : toute écriture échoue
    CHECK(f != NULL && fprintfValue(f, number(1)) == 1);
    fclose(f);
    CHECK(fprintfValue(NULL, number(1)) == 1);
    return 0;
}

static int testDiskFull(void){
#ifdef _WIN32
    return SKIPPED;
#else
    FILE* f = fopen("/dev/full", "wb");
    CHECK(f != NULL && fprintfValue(f, number(1)) == 1);
    fclose(f);
    return 0;
#endif
}

static int testSprintfRefused(void){
    char* full = "x";
    CHECK(sprintfValue(&full, number(1)) == 1 && strcmp(full, "x") == 0);
    CHECK(sprintfValue(NULL, number(1)) == 1);
    return 0;
}

static JsonValue randomValue(int depth){
    static char* texts[] = {"", "a", "\"\\\n\t\x01", "\xC3\xA9\xE2\x82\xAC\xF0\x9F\x98\x80", "{[:,]}", "  x  ", "\\u0041", "/"};
    JsonValue v;
    char key[32];
    switch(randomInt(depth > 0 ? 8 : 6)){
        case 0: newJsonNull(&v); break;
        case 1: newJsonBool(&v, (int)randomInt(2)); break;
        case 2: newJsonNumber(&v, (long long)randomInt(32768) * randomInt(32768) * (randomInt(2) ? 1 : -1)); break;
        case 3: newJsonDecimal(&v, randomInt(32768) / 1000.0); break;
        case 4: newJsonExponencial(&v, "-1.5e-7"); break;
        case 5: newJsonString(&v, texts[randomInt(COUNT(texts))]); break;
        case 6:
            newJsonArray(&v);
            for(unsigned int n = randomInt(14); n > 0; n--){
                JsonValue child = randomValue(depth - 1);
                addToArray(v.value.array, child, randomInt((unsigned int)v.value.array->nbOfElement + 1));
                freeValue(&child);
            }
        break;
        default:
            newJsonObject(&v);
            for(unsigned int n = randomInt(14); n > 0; n--){
                JsonValue child = randomValue(depth - 1);
                sprintf(key, "%s%u", texts[randomInt(COUNT(texts))], n);
                addToObject(v.value.object, key, child, randomInt((unsigned int)v.value.object->nbOfElement + 1));
                freeValue(&child);
            }
    }
    return v;
}

static int testRandomRoundTrip(void){
    for(int i = 0; i < 1500; i++){
        JsonValue v = randomValue(4);
        CHECK(survives(v) && linksOk(v));
        freeValue(&v);
    }
    return 0;
}

//////////////////////////////////////////// MEMORY ////////////////////////////////////////////

#define SECRET "S3cr3tMdp"

static int testSecretErased(void){
    const char* json = "{\"id\":\"" SECRET "\",\"" SECRET "\":[\"" SECRET "\"],\"n\":{\"m\":\"" SECRET "\"}}";
    CHECK(writeFile("secret.json", json, strlen(json)) == 0);
    memWatch(SECRET, strlen(SECRET));
    JsonValue v = initCsonFromFile("secret.json"), copy;
    CHECK(v.type == JSON_OBJECT);
    CHECK(memDirty == 0);   // lecture : ni le texte du fichier ni les tampons ne gardent le secret
    CHECK(cpyValue(&copy, &v) == 0 && isEqualValue(v, copy));
    freeValue(&v);
    CHECK(getIndexFromObjectWithKey(copy.value.object, SECRET) == 1);
    CHECK(removeFromObject(copy.value.object, 1) == 0);
    freeValue(&copy);
    CHECK(memDirty == 0);
    return 0;
}

static int testSecretErasedEdits(void){
    memWatch(SECRET, strlen(SECRET));
    JsonValue o, s;
    newJsonObject(&o);
    CHECK(newJsonString(&s, "\"" SECRET) == 0);
    CHECK(addToObject(o.value.object, SECRET, s, 0) == 0 && addToObject(o.value.object, SECRET, s, 0) == 1);
    JsonPair p = {"b", s};
    CHECK(modifyObject(o.value.object, p, 0) == 0);
    p.value = number(1);
    CHECK(modifyObject(o.value.object, p, 0) == 0);
    freeValue(&s);
    freeValue(&o);
    CHECK(memDirty == 0);
    return 0;
}

static int testSecretErasedOnError(void){
    memWatch(SECRET, strlen(SECRET));
    CHECK(refused("{\"a\":\"" SECRET "\",\"b\":{\"" SECRET "\":1,\"" SECRET "\":2}}"));
    CHECK(refused("{\"a\":\"" SECRET "\",}"));
    char* clear = NULL;
    CHECK(unescapeString(&clear, SECRET "\\x") == 1 && clear == NULL);
    CHECK(memDirty == 0);
    CHECK(writeFile("nul.json", "[\"\0" SECRET "\"]", 5 + strlen(SECRET)) == 0);
    CHECK(initCsonFromFile("nul.json").type == JSON_ERROR);
    CHECK(memDirty == 0);
    return 0;
}

static int testNumberTextErased(void){
    memWatch("73918462", 8);
    JsonValue v = parse("{\"pin\":73918462,\"dec\":73918462.5,\"exp\":73918462e3,\"big\":7391846273918462739184627391}");
    CHECK(v.type == JSON_OBJECT);
    freeValue(&v);
    CHECK(memDirty == 0);
    return 0;
}

static int testNumberValueErased(void){
    long long pin = 739184620518273LL;   // cherché cette fois sous sa forme binaire (les 8 octets du long long)
    memWatch(&pin, sizeof(pin));
    JsonValue v = parse("{\"pin\":739184620518273}");
    CHECK(v.type == JSON_OBJECT && get(v, "pin")->value.integer == pin);
    freeValue(&v);
    CHECK(memDirty == 0);
    return 0;
}

// Même recherche quand la liste change de taille : l'ancien bloc doit être effacé aussi
static int testNumberErasedResize(void){
    long long pin = 739184620518273LL;
    memWatch(&pin, sizeof(pin));
    // lecture de plus de 10 éléments
    JsonValue a = parse("[739184620518273,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21]");
    JsonValue o = parse("{\"pin\":739184620518273,\"a\":1,\"b\":1,\"c\":1,\"d\":1,\"e\":1,\"f\":1,\"g\":1,\"h\":1,\"i\":1,\"j\":1}");
    CHECK(a.type == JSON_ARRAY && o.type == JSON_OBJECT && memDirty == 0);
    // ajouts : le PIN est décalé, et les listes sont agrandies
    char key[16];
    for(int i = 0; i < 50; i++){
        sprintf(key, "k%d", i);
        CHECK(addToObject(o.value.object, key, number(i), 0) == 0 && addToArray(a.value.array, number(i), 0) == 0);
    }
    CHECK(memDirty == 0);
    // suppressions : le PIN finit en dernier, puis il est supprimé
    while(sizeOf(o) > 5){
        CHECK(removeFromObject(o.value.object, get(o, "pin") == &o.value.object->listeOfPair[0].value ? 1 : 0) == 0);
    }
    while(sizeOf(a) > 5){
        CHECK(removeFromArray(a.value.array, a.value.array->listeOfValue[0].value.integer == pin ? 1 : 0) == 0);
    }
    CHECK(get(o, "pin") != NULL && get(o, "pin")->value.integer == pin && getIndexFromArray(a.value.array, number(pin)) != NOT_FOUND);
    CHECK(removeFromObject(o.value.object, getIndexFromObjectWithKey(o.value.object, "pin")) == 0);
    CHECK(removeFromArray(a.value.array, getIndexFromArray(a.value.array, number(pin))) == 0);
    freeValue(&o);
    freeValue(&a);
    CHECK(memDirty == 0);
    return 0;
}

static int testStringToZero(void){
    char text[] = "abcdef";
    stringToZero(text, 3);
    CHECK(memcmp(text, "\0\0\0def", 7) == 0);
    stringToZero(NULL, 10);
    return 0;
}

static int hasError(JsonValue v){
    if(v.type == JSON_ERROR){
        return 1;
    }
    for(size_t i = 0; i < sizeOf(v); i++){
        if(hasError(childAt(v, i))){
            return 1;
        }
    }
    return 0;
}

// Refait la lecture en faisant échouer la 1re allocation, puis la 2e... : toujours un JSON_ERROR, jamais de fuite
static int readWithFailures(const char* json){
    char* text = copyText(json);
    long live = memLive;
    for(long n = 0; ; n++){
        strcpy(text, json);
        memFailed = 0;
        memFailAt = n;
        JsonValue v = initCson(text);
        memFailAt = -1;
        if(!memFailed){
            CHECK(v.type != JSON_ERROR);
            freeValue(&v);
            break;
        }
        int failed = v.type == JSON_ERROR;
        if(!failed){
            explain("allocation %ld refusee, mais lecture annoncee reussie%s", n, hasError(v) ? " (JSON_ERROR cache a l'interieur)" : "");
        }
        freeValue(&v);
        CHECK_TEXT(failed, json);
        CHECK_TEXT(memLive == live, json);
    }
    free(text);
    return 0;
}

static int testFullMemoryRead(void){
    CHECK(readWithFailures("{\"a\":[1,1.5,1e5,\"x\",\"\"],\"b\":{\"c\":123456789012345678901,\"d\":{}}}") == 0);
    CHECK(readWithFailures("[1,2,3,4,5,6,7,8,9,10,11]") == 0);
    CHECK(readWithFailures("{\"a\":1,\"b\":1,\"c\":1,\"d\":1,\"e\":1,\"f\":1,\"g\":1,\"h\":1,\"i\":1,\"j\":1,\"k\":1}") == 0);
    return 0;
}

static int testFullMemoryLiterals(void){
    CHECK(readWithFailures("true") == 0);
    CHECK(readWithFailures("[true]") == 0);
    CHECK(readWithFailures("{\"a\":false}") == 0);
    CHECK(readWithFailures("[null]") == 0);
    return 0;
}

// Ajout, modification, copie et écriture : en cas d'échec, l'objet de départ doit rester intact
static int testFullMemoryEdits(void){
    JsonValue before = parse(SAMPLE);
    JsonPair p = {"neuf", *get(before, "adr")};
    for(int action = 0; action < 6; action++){
        JsonValue o;
        CHECK(cpyValue(&o, &before) == 0);
        JsonArray* notes = get(o, "notes")->value.array;
        long live = memLive;
        for(long n = 0; ; n++){
            char* text = NULL;
            JsonValue copy = initJsonValue(JSON_NULL);
            memFailed = 0;
            memFailAt = n;
            int state = action == 0 ? addToObject(o.value.object, "neuf", p.value, 0)
                      : action == 1 ? modifyObject(o.value.object, p, 0)
                      : action == 2 ? addToArray(notes, before, 0)
                      : action == 3 ? modifyArray(notes, before, 1)
                      : action == 4 ? cpyValue(&copy, &before)
                      : sprintfValue(&text, before);
            memFailAt = -1;
            free(text);
            freeValue(&copy);
            CHECK(state == memFailed);
            if(!memFailed){
                break;
            }
            CHECK(memLive == live);
            CHECK(isEqualValue(o, before) && linksOk(o));
        }
        freeValue(&o);
    }
    freeValue(&before);
    return 0;
}

// Copie par-dessus un objet / tableau déjà rempli : après un échec, dest doit rester utilisable
static int testFullMemoryCopyOver(void){
    for(int array = 0; array < 2; array++){
        JsonValue src = parse(array ? "[[1],\"x\"]" : "{\"a\":{\"b\":1},\"c\":\"x\"}");
        long live = memLive;
        for(long n = 0; ; n++){
            JsonValue dest = parse(array ? "[1,2]" : "{\"v\":1,\"w\":2}");
            memFailed = 0;
            memFailAt = n;
            int state = array ? cpyArray(dest.value.array, src.value.array) : cpyObject(dest.value.object, src.value.object);
            memFailAt = -1;
            CHECK(state == memFailed);
            int noList = array ? dest.value.array->listeOfValue == NULL : dest.value.object->listeOfPair == NULL;
            CHECK(sizeOf(dest) == 0 || !noList);   // sinon le freeValue suivant lit une liste NULL
            freeValue(&dest);
            CHECK(memLive == live);
            if(!memFailed){
                break;
            }
        }
        freeValue(&src);
    }
    return 0;
}

//////////////////////////////////////////// ROBUSTNESS ////////////////////////////////////////////

static int testTruncated(void){
    char text[] = SAMPLE;
    for(size_t size = strlen(text); size-- > 0; ){
        text[size] = '\0';
        CHECK_TEXT(refused(text), text);
    }
    return 0;
}

// 20 000 textes abîmés : jamais de plantage ni de fuite, et tout ce qui est accepté se réécrit et se relit
static int testDamaged(void){
    static const char bytes[] = "{}[]\",:\\u0019.eE+-tfn \n\x01\x80\xC3\xFF";
    char text[sizeof(SAMPLE)];
    int valid = 0;
    for(int i = 0; i < 20000; i++){
        strcpy(text, SAMPLE);
        for(unsigned int n = 1 + randomInt(3); n > 0; n--){
            text[randomInt(sizeof(SAMPLE) - 1)] = bytes[randomInt(sizeof(bytes) - 1)];
        }
        JsonValue v = parse(text);
        if(v.type != JSON_ERROR){
            valid++;
            CHECK_TEXT(survives(v) && linksOk(v), text);
        }
        freeValue(&v);
        CHECK_TEXT(memLive == 0, text);
    }
    CHECK(valid > 100);     // sinon le test ne vérifie presque rien
    return 0;
}

//////////////////////////////////////////// JSONTESTSUITE ////////////////////////////////////////////
/* Les 318 fichiers de test_parsing/ de JSONTestSuite, de Nicolas Seriot (version du 2024-11-22) :
 *     https://github.com/nst/JSONTestSuite
 * Le début du nom donne le résultat attendu : y_ = accepté, n_ = refusé, i_ = au choix du parseur.
 *
 * MIT License
 *
 * Copyright (c) 2016 Nicolas Seriot
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

typedef struct {
    const char* name;
    const char* data;
    size_t size;      // peut contenir des octets NUL : strlen ne suffit pas
    int repeat;       // data est écrit repeat fois
} SuiteFile;

static const SuiteFile SUITE[] = {
    {"i_number_double_huge_neg_exp", "[123.456e-789]", 14, 1},
    {"i_number_huge_exp", "[0.4e00669999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999999969999999006]", 137, 1},
    {"i_number_neg_int_huge_exp", "[-1e+9999]", 10, 1},
    {"i_number_pos_double_huge_exp", "[1.5e+9999]", 11, 1},
    {"i_number_real_neg_overflow", "[-123123e100000]", 16, 1},
    {"i_number_real_pos_overflow", "[123123e100000]", 15, 1},
    {"i_number_real_underflow", "[123e-10000000]", 15, 1},
    {"i_number_too_big_neg_int", "[-123123123123123123123123123123]", 33, 1},
    {"i_number_too_big_pos_int", "[100000000000000000000]", 23, 1},
    {"i_number_very_big_negative_int", "[-237462374673276894279832749832423479823246327846]", 51, 1},
    {"i_object_key_lone_2nd_surrogate", "{\"\\uDFAA\":0}", 12, 1},
    {"i_string_1st_surrogate_but_2nd_missing", "[\"\\uDADA\"]", 10, 1},
    {"i_string_1st_valid_surrogate_2nd_invalid", "[\"\\uD888\\u1234\"]", 16, 1},
    {"i_string_UTF-16LE_with_BOM", "\377\376[\000\"\000\351\000\"\000]\000", 12, 1},
    {"i_string_UTF-8_invalid_sequence", "[\"\346\227\245\321\210\372\"]", 10, 1},
    {"i_string_UTF8_surrogate_U+D800", "[\"\355\240\200\"]", 7, 1},
    {"i_string_incomplete_surrogate_and_escape_valid", "[\"\\uD800\\n\"]", 12, 1},
    {"i_string_incomplete_surrogate_pair", "[\"\\uDd1ea\"]", 11, 1},
    {"i_string_incomplete_surrogates_escape_valid", "[\"\\uD800\\uD800\\n\"]", 18, 1},
    {"i_string_invalid_lonely_surrogate", "[\"\\ud800\"]", 10, 1},
    {"i_string_invalid_surrogate", "[\"\\ud800abc\"]", 13, 1},
    {"i_string_invalid_utf-8", "[\"\377\"]", 5, 1},
    {"i_string_inverted_surrogates_U+1D11E", "[\"\\uDd1e\\uD834\"]", 16, 1},
    {"i_string_iso_latin_1", "[\"\351\"]", 5, 1},
    {"i_string_lone_second_surrogate", "[\"\\uDFAA\"]", 10, 1},
    {"i_string_lone_utf8_continuation_byte", "[\"\201\"]", 5, 1},
    {"i_string_not_in_unicode_range", "[\"\364\277\277\277\"]", 8, 1},
    {"i_string_overlong_sequence_2_bytes", "[\"\300\257\"]", 6, 1},
    {"i_string_overlong_sequence_6_bytes", "[\"\374\203\277\277\277\277\"]", 10, 1},
    {"i_string_overlong_sequence_6_bytes_null", "[\"\374\200\200\200\200\200\"]", 10, 1},
    {"i_string_truncated-utf-8", "[\"\340\377\"]", 6, 1},
    {"i_string_utf16BE_no_BOM", "\000[\000\"\000\351\000\"\000]", 10, 1},
    {"i_string_utf16LE_no_BOM", "[\000\"\000\351\000\"\000]\000", 10, 1},
    {"i_structure_500_nested_arrays", "[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]]", 1000, 1},
    {"i_structure_UTF-8_BOM_empty_object", "\357\273\277{}", 5, 1},
    {"n_array_1_true_without_comma", "[1 true]", 8, 1},
    {"n_array_a_invalid_utf8", "[a\345]", 4, 1},
    {"n_array_colon_instead_of_comma", "[\"\": 1]", 7, 1},
    {"n_array_comma_after_close", "[\"\"],", 5, 1},
    {"n_array_comma_and_number", "[,1]", 4, 1},
    {"n_array_double_comma", "[1,,2]", 6, 1},
    {"n_array_double_extra_comma", "[\"x\",,]", 7, 1},
    {"n_array_extra_close", "[\"x\"]]", 6, 1},
    {"n_array_extra_comma", "[\"\",]", 5, 1},
    {"n_array_incomplete", "[\"x\"", 4, 1},
    {"n_array_incomplete_invalid_value", "[x", 2, 1},
    {"n_array_inner_array_no_comma", "[3[4]]", 6, 1},
    {"n_array_invalid_utf8", "[\377]", 3, 1},
    {"n_array_items_separated_by_semicolon", "[1:2]", 5, 1},
    {"n_array_just_comma", "[,]", 3, 1},
    {"n_array_just_minus", "[-]", 3, 1},
    {"n_array_missing_value", "[   , \"\"]", 9, 1},
    {"n_array_newlines_unclosed", "[\"a\",\n4\n,1,", 11, 1},
    {"n_array_number_and_comma", "[1,]", 4, 1},
    {"n_array_number_and_several_commas", "[1,,]", 5, 1},
    {"n_array_spaces_vertical_tab_formfeed", "[\"\013a\"\\f]", 8, 1},
    {"n_array_star_inside", "[*]", 3, 1},
    {"n_array_unclosed", "[\"\"", 3, 1},
    {"n_array_unclosed_trailing_comma", "[1,", 3, 1},
    {"n_array_unclosed_with_new_lines", "[1,\n1\n,1", 8, 1},
    {"n_array_unclosed_with_object_inside", "[{}", 3, 1},
    {"n_incomplete_false", "[fals]", 6, 1},
    {"n_incomplete_null", "[nul]", 5, 1},
    {"n_incomplete_true", "[tru]", 5, 1},
    {"n_multidigit_number_then_00", "123\000", 4, 1},
    {"n_number_++", "[++1234]", 8, 1},
    {"n_number_+1", "[+1]", 4, 1},
    {"n_number_+Inf", "[+Inf]", 6, 1},
    {"n_number_-01", "[-01]", 5, 1},
    {"n_number_-1.0.", "[-1.0.]", 7, 1},
    {"n_number_-2.", "[-2.]", 5, 1},
    {"n_number_-NaN", "[-NaN]", 6, 1},
    {"n_number_.-1", "[.-1]", 5, 1},
    {"n_number_.2e-3", "[.2e-3]", 7, 1},
    {"n_number_0.1.2", "[0.1.2]", 7, 1},
    {"n_number_0.3e+", "[0.3e+]", 7, 1},
    {"n_number_0.3e", "[0.3e]", 6, 1},
    {"n_number_0.e1", "[0.e1]", 6, 1},
    {"n_number_0_capital_E+", "[0E+]", 5, 1},
    {"n_number_0_capital_E", "[0E]", 4, 1},
    {"n_number_0e+", "[0e+]", 5, 1},
    {"n_number_0e", "[0e]", 4, 1},
    {"n_number_1.0e+", "[1.0e+]", 7, 1},
    {"n_number_1.0e-", "[1.0e-]", 7, 1},
    {"n_number_1.0e", "[1.0e]", 6, 1},
    {"n_number_1_000", "[1 000.0]", 9, 1},
    {"n_number_1eE2", "[1eE2]", 6, 1},
    {"n_number_2.e+3", "[2.e+3]", 7, 1},
    {"n_number_2.e-3", "[2.e-3]", 7, 1},
    {"n_number_2.e3", "[2.e3]", 6, 1},
    {"n_number_9.e+", "[9.e+]", 6, 1},
    {"n_number_Inf", "[Inf]", 5, 1},
    {"n_number_NaN", "[NaN]", 5, 1},
    {"n_number_U+FF11_fullwidth_digit_one", "[\357\274\221]", 5, 1},
    {"n_number_expression", "[1+2]", 5, 1},
    {"n_number_hex_1_digit", "[0x1]", 5, 1},
    {"n_number_hex_2_digits", "[0x42]", 6, 1},
    {"n_number_infinity", "[Infinity]", 10, 1},
    {"n_number_invalid+-", "[0e+-1]", 7, 1},
    {"n_number_invalid-negative-real", "[-123.123foo]", 13, 1},
    {"n_number_invalid-utf-8-in-bigger-int", "[123\345]", 6, 1},
    {"n_number_invalid-utf-8-in-exponent", "[1e1\345]", 6, 1},
    {"n_number_invalid-utf-8-in-int", "[0\345]\n", 5, 1},
    {"n_number_minus_infinity", "[-Infinity]", 11, 1},
    {"n_number_minus_sign_with_trailing_garbage", "[-foo]", 6, 1},
    {"n_number_minus_space_1", "[- 1]", 5, 1},
    {"n_number_neg_int_starting_with_zero", "[-012]", 6, 1},
    {"n_number_neg_real_without_int_part", "[-.123]", 7, 1},
    {"n_number_neg_with_garbage_at_end", "[-1x]", 5, 1},
    {"n_number_real_garbage_after_e", "[1ea]", 5, 1},
    {"n_number_real_with_invalid_utf8_after_e", "[1e\345]", 5, 1},
    {"n_number_real_without_fractional_part", "[1.]", 4, 1},
    {"n_number_starting_with_dot", "[.123]", 6, 1},
    {"n_number_with_alpha", "[1.2a-3]", 8, 1},
    {"n_number_with_alpha_char", "[1.8011670033376514H-308]", 25, 1},
    {"n_number_with_leading_zero", "[012]", 5, 1},
    {"n_object_bad_value", "[\"x\", truth]", 12, 1},
    {"n_object_bracket_key", "{[: \"x\"}\n", 9, 1},
    {"n_object_comma_instead_of_colon", "{\"x\", null}", 11, 1},
    {"n_object_double_colon", "{\"x\"::\"b\"}", 10, 1},
    {"n_object_emoji", "{\360\237\207\250\360\237\207\255}", 10, 1},
    {"n_object_garbage_at_end", "{\"a\":\"a\" 123}", 13, 1},
    {"n_object_key_with_single_quotes", "{key: 'value'}", 14, 1},
    {"n_object_lone_continuation_byte_in_key_and_trailing_comma", "{\"\271\":\"0\",}", 10, 1},
    {"n_object_missing_colon", "{\"a\" b}", 7, 1},
    {"n_object_missing_key", "{:\"b\"}", 6, 1},
    {"n_object_missing_semicolon", "{\"a\" \"b\"}", 9, 1},
    {"n_object_missing_value", "{\"a\":", 5, 1},
    {"n_object_no-colon", "{\"a\"", 4, 1},
    {"n_object_non_string_key", "{1:1}", 5, 1},
    {"n_object_non_string_key_but_huge_number_instead", "{9999E9999:1}", 13, 1},
    {"n_object_repeated_null_null", "{null:null,null:null}", 21, 1},
    {"n_object_several_trailing_commas", "{\"id\":0,,,,,}", 13, 1},
    {"n_object_single_quote", "{'a':0}", 7, 1},
    {"n_object_trailing_comma", "{\"id\":0,}", 9, 1},
    {"n_object_trailing_comment", "{\"a\":\"b\"}/**/", 13, 1},
    {"n_object_trailing_comment_open", "{\"a\":\"b\"}/**//", 14, 1},
    {"n_object_trailing_comment_slash_open", "{\"a\":\"b\"}//", 11, 1},
    {"n_object_trailing_comment_slash_open_incomplete", "{\"a\":\"b\"}/", 10, 1},
    {"n_object_two_commas_in_a_row", "{\"a\":\"b\",,\"c\":\"d\"}", 18, 1},
    {"n_object_unquoted_key", "{a: \"b\"}", 8, 1},
    {"n_object_unterminated-value", "{\"a\":\"a", 7, 1},
    {"n_object_with_single_string", "{ \"foo\" : \"bar\", \"a\" }", 22, 1},
    {"n_object_with_trailing_garbage", "{\"a\":\"b\"}#", 10, 1},
    {"n_single_space", " ", 1, 1},
    {"n_string_1_surrogate_then_escape", "[\"\\uD800\\\"]", 11, 1},
    {"n_string_1_surrogate_then_escape_u", "[\"\\uD800\\u\"]", 12, 1},
    {"n_string_1_surrogate_then_escape_u1", "[\"\\uD800\\u1\"]", 13, 1},
    {"n_string_1_surrogate_then_escape_u1x", "[\"\\uD800\\u1x\"]", 14, 1},
    {"n_string_accentuated_char_no_quotes", "[\303\251]", 4, 1},
    {"n_string_backslash_00", "[\"\\\000\"]", 6, 1},
    {"n_string_escape_x", "[\"\\x00\"]", 8, 1},
    {"n_string_escaped_backslash_bad", "[\"\\\\\\\"]", 7, 1},
    {"n_string_escaped_ctrl_char_tab", "[\"\\\011\"]", 6, 1},
    {"n_string_escaped_emoji", "[\"\\\360\237\214\200\"]", 9, 1},
    {"n_string_incomplete_escape", "[\"\\\"]", 5, 1},
    {"n_string_incomplete_escaped_character", "[\"\\u00A\"]", 9, 1},
    {"n_string_incomplete_surrogate", "[\"\\uD834\\uDd\"]", 14, 1},
    {"n_string_incomplete_surrogate_escape_invalid", "[\"\\uD800\\uD800\\x\"]", 18, 1},
    {"n_string_invalid-utf-8-in-escape", "[\"\\u\345\"]", 7, 1},
    {"n_string_invalid_backslash_esc", "[\"\\a\"]", 6, 1},
    {"n_string_invalid_unicode_escape", "[\"\\uqqqq\"]", 10, 1},
    {"n_string_invalid_utf8_after_escape", "[\"\\\345\"]", 6, 1},
    {"n_string_leading_uescaped_thinspace", "[\\u0020\"asd\"]", 13, 1},
    {"n_string_no_quotes_with_bad_escape", "[\\n]", 4, 1},
    {"n_string_single_doublequote", "\"", 1, 1},
    {"n_string_single_quote", "['single quote']", 16, 1},
    {"n_string_single_string_no_double_quotes", "abc", 3, 1},
    {"n_string_start_escape_unclosed", "[\"\\", 3, 1},
    {"n_string_unescaped_ctrl_char", "[\"a\000a\"]", 7, 1},
    {"n_string_unescaped_newline", "[\"new\nline\"]", 12, 1},
    {"n_string_unescaped_tab", "[\"\011\"]", 5, 1},
    {"n_string_unicode_CapitalU", "\"\\UA66D\"", 8, 1},
    {"n_string_with_trailing_garbage", "\"\"x", 3, 1},
    {"n_structure_100000_opening_arrays", "[", 1, 100000},   // répété 100000 fois
    {"n_structure_U+2060_word_joined", "[\342\201\240]", 5, 1},
    {"n_structure_UTF8_BOM_no_data", "\357\273\277", 3, 1},
    {"n_structure_angle_bracket_.", "<.>", 3, 1},
    {"n_structure_angle_bracket_null", "[<null>]", 8, 1},
    {"n_structure_array_trailing_garbage", "[1]x", 4, 1},
    {"n_structure_array_with_extra_array_close", "[1]]", 4, 1},
    {"n_structure_array_with_unclosed_string", "[\"asd]", 6, 1},
    {"n_structure_ascii-unicode-identifier", "a\303\245", 3, 1},
    {"n_structure_capitalized_True", "[True]", 6, 1},
    {"n_structure_close_unopened_array", "1]", 2, 1},
    {"n_structure_comma_instead_of_closing_brace", "{\"x\": true,", 11, 1},
    {"n_structure_double_array", "[][]", 4, 1},
    {"n_structure_end_array", "]", 1, 1},
    {"n_structure_incomplete_UTF8_BOM", "\357\273{}", 4, 1},
    {"n_structure_lone-invalid-utf-8", "\345", 1, 1},
    {"n_structure_lone-open-bracket", "[", 1, 1},
    {"n_structure_no_data", "", 0, 1},
    {"n_structure_null-byte-outside-string", "[\000]", 3, 1},
    {"n_structure_number_with_trailing_garbage", "2@", 2, 1},
    {"n_structure_object_followed_by_closing_object", "{}}", 3, 1},
    {"n_structure_object_unclosed_no_value", "{\"\":", 4, 1},
    {"n_structure_object_with_comment", "{\"a\":/*comment*/\"b\"}", 20, 1},
    {"n_structure_object_with_trailing_garbage", "{\"a\": true} \"x\"", 15, 1},
    {"n_structure_open_array_apostrophe", "['", 2, 1},
    {"n_structure_open_array_comma", "[,", 2, 1},
    {"n_structure_open_array_object", "[{\"\":", 5, 50000},   // répété 50000 fois
    {"n_structure_open_array_open_object", "[{", 2, 1},
    {"n_structure_open_array_open_string", "[\"a", 3, 1},
    {"n_structure_open_array_string", "[\"a\"", 4, 1},
    {"n_structure_open_object", "{", 1, 1},
    {"n_structure_open_object_close_array", "{]", 2, 1},
    {"n_structure_open_object_comma", "{,", 2, 1},
    {"n_structure_open_object_open_array", "{[", 2, 1},
    {"n_structure_open_object_open_string", "{\"a", 3, 1},
    {"n_structure_open_object_string_with_apostrophes", "{'a'", 4, 1},
    {"n_structure_open_open", "[\"\\{[\"\\{[\"\\{[\"\\{", 16, 1},
    {"n_structure_single_eacute", "\351", 1, 1},
    {"n_structure_single_star", "*", 1, 1},
    {"n_structure_trailing_#", "{\"a\":\"b\"}#{}", 12, 1},
    {"n_structure_uescaped_LF_before_string", "[\\u000A\"\"]", 10, 1},
    {"n_structure_unclosed_array", "[1", 2, 1},
    {"n_structure_unclosed_array_partial_null", "[ false, nul", 12, 1},
    {"n_structure_unclosed_array_unfinished_false", "[ true, fals", 12, 1},
    {"n_structure_unclosed_array_unfinished_true", "[ false, tru", 12, 1},
    {"n_structure_unclosed_object", "{\"asd\":\"asd\"", 12, 1},
    {"n_structure_unicode-identifier", "\303\245", 2, 1},
    {"n_structure_whitespace_U+2060_word_joiner", "[\342\201\240]", 5, 1},
    {"n_structure_whitespace_formfeed", "[\014]", 3, 1},
    {"y_array_arraysWithSpaces", "[[]   ]", 7, 1},
    {"y_array_empty-string", "[\"\"]", 4, 1},
    {"y_array_empty", "[]", 2, 1},
    {"y_array_ending_with_newline", "[\"a\"]", 5, 1},
    {"y_array_false", "[false]", 7, 1},
    {"y_array_heterogeneous", "[null, 1, \"1\", {}]", 18, 1},
    {"y_array_null", "[null]", 6, 1},
    {"y_array_with_1_and_newline", "[1\n]", 4, 1},
    {"y_array_with_leading_space", " [1]", 4, 1},
    {"y_array_with_several_null", "[1,null,null,null,2]", 20, 1},
    {"y_array_with_trailing_space", "[2] ", 4, 1},
    {"y_number", "[123e65]", 8, 1},
    {"y_number_0e+1", "[0e+1]", 6, 1},
    {"y_number_0e1", "[0e1]", 5, 1},
    {"y_number_after_space", "[ 4]", 4, 1},
    {"y_number_double_close_to_zero", "[-0.000000000000000000000000000000000000000000000000000000000000000000000000000001]\n", 84, 1},
    {"y_number_int_with_exp", "[20e1]", 6, 1},
    {"y_number_minus_zero", "[-0]", 4, 1},
    {"y_number_negative_int", "[-123]", 6, 1},
    {"y_number_negative_one", "[-1]", 4, 1},
    {"y_number_negative_zero", "[-0]", 4, 1},
    {"y_number_real_capital_e", "[1E22]", 6, 1},
    {"y_number_real_capital_e_neg_exp", "[1E-2]", 6, 1},
    {"y_number_real_capital_e_pos_exp", "[1E+2]", 6, 1},
    {"y_number_real_exponent", "[123e45]", 8, 1},
    {"y_number_real_fraction_exponent", "[123.456e78]", 12, 1},
    {"y_number_real_neg_exp", "[1e-2]", 6, 1},
    {"y_number_real_pos_exponent", "[1e+2]", 6, 1},
    {"y_number_simple_int", "[123]", 5, 1},
    {"y_number_simple_real", "[123.456789]", 12, 1},
    {"y_object", "{\"asd\":\"sdf\", \"dfg\":\"fgh\"}", 26, 1},
    {"y_object_basic", "{\"asd\":\"sdf\"}", 13, 1},
    {"y_object_duplicated_key", "{\"a\":\"b\",\"a\":\"c\"}", 17, 1},
    {"y_object_duplicated_key_and_value", "{\"a\":\"b\",\"a\":\"b\"}", 17, 1},
    {"y_object_empty", "{}", 2, 1},
    {"y_object_empty_key", "{\"\":0}", 6, 1},
    {"y_object_escaped_null_in_key", "{\"foo\\u0000bar\": 42}", 20, 1},
    {"y_object_extreme_numbers", "{ \"min\": -1.0e+28, \"max\": 1.0e+28 }", 35, 1},
    {"y_object_long_strings", "{\"x\":[{\"id\": \"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\"}], \"id\": \"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\"}", 108, 1},
    {"y_object_simple", "{\"a\":[]}", 8, 1},
    {"y_object_string_unicode", "{\"title\":\"\\u041f\\u043e\\u043b\\u0442\\u043e\\u0440\\u0430 \\u0417\\u0435\\u043c\\u043b\\u0435\\u043a\\u043e\\u043f\\u0430\" }", 110, 1},
    {"y_object_with_newlines", "{\n\"a\": \"b\"\n}", 12, 1},
    {"y_string_1_2_3_bytes_UTF-8_sequences", "[\"\\u0060\\u012a\\u12AB\"]", 22, 1},
    {"y_string_accepted_surrogate_pair", "[\"\\uD801\\udc37\"]", 16, 1},
    {"y_string_accepted_surrogate_pairs", "[\"\\ud83d\\ude39\\ud83d\\udc8d\"]", 28, 1},
    {"y_string_allowed_escapes", "[\"\\\"\\\\\\/\\b\\f\\n\\r\\t\"]", 20, 1},
    {"y_string_backslash_and_u_escaped_zero", "[\"\\\\u0000\"]", 11, 1},
    {"y_string_backslash_doublequotes", "[\"\\\"\"]", 6, 1},
    {"y_string_comments", "[\"a/*b*/c/*d//e\"]", 17, 1},
    {"y_string_double_escape_a", "[\"\\\\a\"]", 7, 1},
    {"y_string_double_escape_n", "[\"\\\\n\"]", 7, 1},
    {"y_string_escaped_control_character", "[\"\\u0012\"]", 10, 1},
    {"y_string_escaped_noncharacter", "[\"\\uFFFF\"]", 10, 1},
    {"y_string_in_array", "[\"asd\"]", 7, 1},
    {"y_string_in_array_with_leading_space", "[ \"asd\"]", 8, 1},
    {"y_string_last_surrogates_1_and_2", "[\"\\uDBFF\\uDFFF\"]", 16, 1},
    {"y_string_nbsp_uescaped", "[\"new\\u00A0line\"]", 17, 1},
    {"y_string_nonCharacterInUTF-8_U+10FFFF", "[\"\364\217\277\277\"]", 8, 1},
    {"y_string_nonCharacterInUTF-8_U+FFFF", "[\"\357\277\277\"]", 7, 1},
    {"y_string_null_escape", "[\"\\u0000\"]", 10, 1},
    {"y_string_one-byte-utf-8", "[\"\\u002c\"]", 10, 1},
    {"y_string_pi", "[\"\317\200\"]", 6, 1},
    {"y_string_reservedCharacterInUTF-8_U+1BFFF", "[\"\360\233\277\277\"]", 8, 1},
    {"y_string_simple_ascii", "[\"asd \"]", 8, 1},
    {"y_string_space", "\" \"", 3, 1},
    {"y_string_surrogates_U+1D11E_MUSICAL_SYMBOL_G_CLEF", "[\"\\uD834\\uDd1e\"]", 16, 1},
    {"y_string_three-byte-utf-8", "[\"\\u0821\"]", 10, 1},
    {"y_string_two-byte-utf-8", "[\"\\u0123\"]", 10, 1},
    {"y_string_u+2028_line_sep", "[\"\342\200\250\"]", 7, 1},
    {"y_string_u+2029_par_sep", "[\"\342\200\251\"]", 7, 1},
    {"y_string_uEscape", "[\"\\u0061\\u30af\\u30EA\\u30b9\"]", 28, 1},
    {"y_string_uescaped_newline", "[\"new\\u000Aline\"]", 17, 1},
    {"y_string_unescaped_char_delete", "[\"\177\"]", 5, 1},
    {"y_string_unicode", "[\"\\uA66D\"]", 10, 1},
    {"y_string_unicodeEscapedBackslash", "[\"\\u005C\"]", 10, 1},
    {"y_string_unicode_2", "[\"\342\215\202\343\210\264\342\215\202\"]", 13, 1},
    {"y_string_unicode_U+10FFFE_nonchar", "[\"\\uDBFF\\uDFFE\"]", 16, 1},
    {"y_string_unicode_U+1FFFE_nonchar", "[\"\\uD83F\\uDFFE\"]", 16, 1},
    {"y_string_unicode_U+200B_ZERO_WIDTH_SPACE", "[\"\\u200B\"]", 10, 1},
    {"y_string_unicode_U+2064_invisible_plus", "[\"\\u2064\"]", 10, 1},
    {"y_string_unicode_U+FDD0_nonchar", "[\"\\uFDD0\"]", 10, 1},
    {"y_string_unicode_U+FFFE_nonchar", "[\"\\uFFFE\"]", 10, 1},
    {"y_string_unicode_escaped_double_quote", "[\"\\u0022\"]", 10, 1},
    {"y_string_utf8", "[\"\342\202\254\360\235\204\236\"]", 11, 1},
    {"y_string_with_del_character", "[\"a\177a\"]", 7, 1},
    {"y_structure_lonely_false", "false", 5, 1},
    {"y_structure_lonely_int", "42", 2, 1},
    {"y_structure_lonely_negative_real", "-0.1", 4, 1},
    {"y_structure_lonely_null", "null", 4, 1},
    {"y_structure_lonely_string", "\"asd\"", 5, 1},
    {"y_structure_lonely_true", "true", 4, 1},
    {"y_structure_string_empty", "\"\"", 2, 1},
    {"y_structure_trailing_newline", "[\"a\"]\n", 6, 1},
    {"y_structure_true_in_array", "[true]", 6, 1},
    {"y_structure_whitespace_array", " [] ", 4, 1},
};

// Refusés volontairement (voir le README) : clés en double, et nombre de plus de 63 caractères
static const char* const SUITE_EXCEPTIONS[] = {"y_object_duplicated_key", "y_object_duplicated_key_and_value", "y_number_double_close_to_zero"};

static int isException(const char* name){
    for(size_t i = 0; i < COUNT(SUITE_EXCEPTIONS); i++){
        if(strcmp(name, SUITE_EXCEPTIONS[i]) == 0){
            return 1;
        }
    }
    return 0;
}

// Lit le texte comme un vrai fichier. Renvoie 1 s'il est accepté, 0 s'il est refusé,
// -1 si CSON se trompe ensuite : fuite, ou valeur différente une fois écrite puis relue
static int suiteRead(const SuiteFile* file){
    FILE* f = fopen("suite.json", "wb");
    if(f == NULL){
        return -1;
    }
    for(int i = 0; i < file->repeat; i++){
        fwrite(file->data, 1, file->size, f);
    }
    fclose(f);
    JsonValue v = initCsonFromFile("suite.json");
    int accepted = v.type != JSON_ERROR;
    int ok = !accepted || (survives(v) && linksOk(v));
    freeValue(&v);
    return ok && memLive == 0 ? accepted : -1;
}

// Vérifie les fichiers dont le nom commence par prefix. count : combien il doit y en avoir
static int suiteGroup(const char* prefix, int count){
    int seen = 0;
    for(size_t i = 0; i < COUNT(SUITE); i++){
        if(strncmp(SUITE[i].name, prefix, strlen(prefix)) != 0 || isException(SUITE[i].name)){
            continue;
        }
        seen++;
        int result = suiteRead(&SUITE[i]);
        CHECK_TEXT(result != -1, SUITE[i].name);
        CHECK_TEXT(prefix[0] == 'i' || result == (prefix[0] == 'y'), SUITE[i].name);
    }
    CHECK_TEXT(seen == count, prefix);
    return 0;
}

static int testSuiteYArray(void){ return suiteGroup("y_array", 11); }
static int testSuiteYNumber(void){ return suiteGroup("y_number", 18); }
static int testSuiteYObject(void){ return suiteGroup("y_object", 10); }
static int testSuiteYString(void){ return suiteGroup("y_string", 43); }
static int testSuiteYStructure(void){ return suiteGroup("y_structure", 10); }
static int testSuiteNArray(void){ return suiteGroup("n_array", 26); }
static int testSuiteNNumber(void){ return suiteGroup("n_number", 51); }
static int testSuiteNObject(void){ return suiteGroup("n_object", 28); }
static int testSuiteNString(void){ return suiteGroup("n_string", 29); }
static int testSuiteNStructure(void){ return suiteGroup("n_structure", 49); }
static int testSuiteNOther(void){
    return suiteGroup("n_incomplete", 3) || suiteGroup("n_multidigit", 1) || suiteGroup("n_single", 1);
}

static int testSuiteFree(void){
    return suiteGroup("i_", 35);
}

static int testSuiteExceptions(void){
    size_t seen = 0;
    for(size_t i = 0; i < COUNT(SUITE); i++){
        if(isException(SUITE[i].name)){
            seen++;
            CHECK_TEXT(suiteRead(&SUITE[i]) == 0, SUITE[i].name);
        }
    }
    CHECK(seen == COUNT(SUITE_EXCEPTIONS));
    return 0;
}

//////////////////////////////////////////// SPEED ////////////////////////////////////////////
// Limite très large (en v1.1 : 22 à 25 s) : elle détecte un retour au temps quadratique, pas un PC lent.

#define BIG 40000
#define LIMIT 5.0

// {"k000000":0,...} de size clés (BIG au maximum). sameKey : toutes les clés identiques
static char* bigObject(int size, int descending, int sameKey){
    char* text = (char*)malloc((size_t)size * 24 + 3);
    size_t pos = 0;
    text[pos++] = '{';
    for(int i = 0; i < size; i++){
        int id = sameKey ? 0 : descending ? size - i : i;
        pos += (size_t)sprintf(text + pos, "%s\"k%06d\":%d", i > 0 ? "," : "", id, i % 1000);
    }
    strcpy(text + pos, "}");
    return text;
}

static int testSpeedAdd(void){
    memAlwaysMove = 0;
    JsonValue o;
    newJsonObject(&o);
    char key[16];
    double start = now();
    for(int i = 0; i < BIG; i++){
        sprintf(key, "site%d", i);
        CHECK(addNumber(o, key, i) == 0);
    }
    CHECK(seconds(start) < LIMIT);
    freeValue(&o);
    return 0;
}

static int testSpeedRead(void){
    memAlwaysMove = 0;
    for(int descending = 0; descending < 2; descending++){
        char* text = bigObject(BIG, descending, 0);
        double start = now();
        JsonValue v = initCson(text);
        CHECK(v.type == JSON_OBJECT && v.value.object->nbOfElement == BIG);
        CHECK(seconds(start) < LIMIT);
        CHECK(getIndexFromObjectWithKey(v.value.object, "k000100") == (size_t)(descending ? BIG - 100 : 100));
        freeValue(&v);
        free(text);
    }
    return 0;
}

static int testSpeedDuplicates(void){
    memAlwaysMove = 0;
    char* text = bigObject(BIG / 2, 0, 1);
    double start = now();
    CHECK(initCson(text).type == JSON_ERROR);
    double time = seconds(start);
    explain("%.2f s", time);
    CHECK(time < 1.0);   // quelques ms si le tri est bon, 2 à 5 s s'il est quadratique
    free(text);
    return 0;
}

static int testSpeedArray(void){
    enum { SIZE = 1000000 };
    memAlwaysMove = 0;
    char* text = (char*)malloc(2 * SIZE + 2);
    for(int i = 0; i < SIZE; i++){
        text[2 * i] = ',';
        text[2 * i + 1] = '7';
    }
    text[0] = '[';
    strcpy(text + 2 * SIZE, "]");
    char* expected = copyText(text);
    double start = now();
    JsonValue v = initCson(text);
    CHECK(v.type == JSON_ARRAY && v.value.array->nbOfElement == SIZE);
    CHECK(writes(v, expected));
    CHECK(seconds(start) < LIMIT);
    freeValue(&v);
    free(expected);
    free(text);
    return 0;
}

//////////////////////////////////////////// liste des tests ////////////////////////////////////////////

typedef struct {
    const char* section;
    const char* name;      // 44 caractères au maximum (alignement du lanceur)
    int (*run)(void);
} Test;

static const Test LIST[] = {
    {"GENERAL", "Version", testVersion},
    {"GENERAL", "Empty value of each type", testInitValue},
    {"GENERAL", "README example", testReadmeExample},

    {"FILE", "Reading a file", testReadFile},
    {"FILE", "Missing file refused", testMissingFile},
    {"FILE", "Empty file refused", testEmptyFile},
    {"FILE", "UTF-8 BOM skipped", testFileBom},
    {"FILE", "NUL byte refused", testFileNul},
    {"FILE", "Windows line endings", testCrlfFile},
    {"FILE", "Folder instead of a file refused", testFolder},
    {"FILE", "Named pipe (unreadable size) refused", testNamedPipe},

    {"SYNTAX", "Any type as root", testRootValues},
    {"SYNTAX", "Whitespace between tokens", testWhitespace},
    {"SYNTAX", "Whitespace inside tokens refused", testWhitespaceInside},
    {"SYNTAX", "NULL or empty text refused", testNullText},
    {"SYNTAX", "Extra commas refused", testExtraCommas},
    {"SYNTAX", "Unclosed values refused", testUnclosed},
    {"SYNTAX", "Text after root refused", testAfterRoot},
    {"SYNTAX", "Malformed objects refused", testObjectSyntax},
    {"SYNTAX", "Wrong literals refused", testLiterals},
    {"SYNTAX", "Comments and single quotes refused", testComments},
    {"SYNTAX", "Depth limit of 512", testDepth},
    {"SYNTAX", "Duplicate keys refused", testDuplicateKeys},
    {"SYNTAX", "Line and column of the error", testErrorPosition},

    {"NUMBERS", "Integers up to long long limits", testIntegers},
    {"NUMBERS", "Bigger integers kept as text", testBigIntegers},
    {"NUMBERS", "Decimals", testDecimals},
    {"NUMBERS", "Exponents and long decimals kept as text", testTextNumbers},
    {"NUMBERS", "Malformed numbers refused", testBadNumbers},
    {"NUMBERS", "Length limit of 63", testNumberLength},
    {"NUMBERS", "Decimals written without loss", testDecimalLossless},
    {"NUMBERS", "Comma locale ignored", testLocale},

    {"STRINGS", "Strings kept as written", testStringsKept},
    {"STRINGS", "Bad escapes refused", testBadEscapes},
    {"STRINGS", "Raw control characters refused", testControlChars},
    {"STRINGS", "Valid UTF-8 accepted", testValidUtf8},
    {"STRINGS", "Invalid UTF-8 refused", testInvalidUtf8},
    {"STRINGS", "Unescape simple sequences", testUnescape},
    {"STRINGS", "Unescape unicode and emojis", testUnescapeUnicode},
    {"STRINGS", "Unescape malformed text refused", testUnescapeRefused},
    {"STRINGS", "Escape then unescape all ASCII", testEscapeAllBytes},

    {"CREATE", "New value of each type", testNewValues},
    {"CREATE", "New string escaped", testNewString},
    {"CREATE", "Boolean other than 0 or 1 refused", testNewBoolRefused},
    {"CREATE", "NaN and infinity refused", testNewDecimalRefused},
    {"CREATE", "Number from text", testNewExponential},
    {"CREATE", "NULL destination refused", testNewNullDest},

    {"OBJECT", "Adding at any index", testObjectAdd},
    {"OBJECT", "Invalid additions refused", testObjectAddRefused},
    {"OBJECT", "Added values are copies", testObjectAddCopies},
    {"OBJECT", "Search by key", testObjectSearch},
    {"OBJECT", "Keys with special characters", testObjectEscapedKeys},
    {"OBJECT", "Removing pairs", testObjectRemove},
    {"OBJECT", "Modifying pairs", testObjectModify},
    {"OBJECT", "Invalid modifications refused", testObjectModifyRefused},
    {"OBJECT", "Search by value", testObjectByValue},
    {"OBJECT", "20000 random operations", testObjectRandom},

    {"ARRAY", "Adding values at any index", testArrayAdd},
    {"ARRAY", "Removing values", testArrayRemove},
    {"ARRAY", "Modifying values", testArrayModify},
    {"ARRAY", "Search in array", testArraySearch},

    {"PARENT", "Parent and key after reading", testParentRead},
    {"PARENT", "Parent and key after changes", testParentChanges},
    {"PARENT", "Parent and key after copy", testParentCopy},

    {"COMPARE AND COPY", "Equal values", testEqual},
    {"COMPARE AND COPY", "Different values", testNotEqual},
    {"COMPARE AND COPY", "Deep copy is independent", testCopy},
    {"COMPARE AND COPY", "Copy over existing content", testCopyOver},
    {"COMPARE AND COPY", "Invalid copies refused", testCopyRefused},

    {"WRITE", "Writing to memory", testSprintf},
    {"WRITE", "Writing to a file", testFprintf},
    {"WRITE", "Writing to the screen", testPrintf},
    {"WRITE", "Write errors detected", testWriteError},
    {"WRITE", "Disk full detected", testDiskFull},
    {"WRITE", "Used destination refused", testSprintfRefused},
    {"WRITE", "1500 random values written and read", testRandomRoundTrip},

    {"MEMORY", "Secrets erased after reading and copy", testSecretErased},
    {"MEMORY", "Secrets erased after changes", testSecretErasedEdits},
    {"MEMORY", "Secrets erased after errors", testSecretErasedOnError},
    {"MEMORY", "Text of numbers erased", testNumberTextErased},
    {"MEMORY", "Value of numbers erased", testNumberValueErased},
    {"MEMORY", "Value of numbers erased after resizing", testNumberErasedResize},
    {"MEMORY", "stringToZero", testStringToZero},
    {"MEMORY", "Full memory while reading", testFullMemoryRead},
    {"MEMORY", "Full memory on true, false, null", testFullMemoryLiterals},
    {"MEMORY", "Full memory while changing or writing", testFullMemoryEdits},
    {"MEMORY", "Full memory while copying over", testFullMemoryCopyOver},

    {"ROBUSTNESS", "Truncated text refused", testTruncated},
    {"ROBUSTNESS", "20000 damaged texts", testDamaged},

    {"JSONTESTSUITE", "11 valid arrays accepted", testSuiteYArray},
    {"JSONTESTSUITE", "18 valid numbers accepted", testSuiteYNumber},
    {"JSONTESTSUITE", "10 valid objects accepted", testSuiteYObject},
    {"JSONTESTSUITE", "43 valid strings accepted", testSuiteYString},
    {"JSONTESTSUITE", "10 valid structures accepted", testSuiteYStructure},
    {"JSONTESTSUITE", "26 invalid arrays refused", testSuiteNArray},
    {"JSONTESTSUITE", "51 invalid numbers refused", testSuiteNNumber},
    {"JSONTESTSUITE", "28 invalid objects refused", testSuiteNObject},
    {"JSONTESTSUITE", "29 invalid strings refused", testSuiteNString},
    {"JSONTESTSUITE", "49 invalid structures refused", testSuiteNStructure},
    {"JSONTESTSUITE", "5 other invalid texts refused", testSuiteNOther},
    {"JSONTESTSUITE", "35 free cases without crash", testSuiteFree},
    {"JSONTESTSUITE", "3 refused on purpose by CSON", testSuiteExceptions},

    {"SPEED", "Adding 40000 keys", testSpeedAdd},
    {"SPEED", "Reading 40000 keys", testSpeedRead},
    {"SPEED", "Refusing 20000 identical keys", testSpeedDuplicates},
    {"SPEED", "Reading and writing 1000000 values", testSpeedArray},
};

// Un test bloqué plus de TIMEOUT secondes arrête le programme
#define TIMEOUT 60
#ifdef _WIN32
static volatile LONG testNumber = 0;
static DWORD WINAPI watchdog(LPVOID unused){
    (void)unused;
    LONG seen = -1;
    for(int elapsed = 0; elapsed < TIMEOUT; elapsed++){
        if(seen != testNumber){
            seen = testNumber;
            elapsed = 0;
        }
        Sleep(1000);
    }
    ExitProcess(124);
}
#endif

#ifdef __SANITIZE_ADDRESS__
// Les fuites sont déjà comptées après chaque test : pas de second rapport à la fin du programme
const char* __asan_default_options(void);
const char* __asan_default_options(void){
    return "detect_leaks=0";
}
#endif

// test <dossier de travail> <premier numéro>
int main(int argc, char** argv){
    if(argc != 3 || chdir(argv[1]) != 0){
        return 2;
    }
#ifdef _WIN32
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);   // pas de fenêtre en cas de plantage
    CreateThread(NULL, 0, watchdog, NULL, 0, NULL);
#endif
    for(int i = atoi(argv[2]); i < (int)COUNT(LIST); i++){
        // Les tests de vitesse ont leur programme : -O2, sans AddressSanitizer
#ifdef SPEED
        if(strcmp(LIST[i].section, "SPEED") != 0) continue;
#else
        if(strcmp(LIST[i].section, "SPEED") == 0) continue;
#endif
        // Remise à zéro : un test ne dépend pas du précédent
        memLive = 0;
        memFailAt = -1;
        memAlwaysMove = 1;
        memWatch(NULL, 0);
        seed = 12345;
        detail[0] = note[0] = '\0';
        setlocale(LC_ALL, "C");

        printf("%d\t%s\t%s\t", i, LIST[i].section, LIST[i].name);
        fflush(stdout);   // si le test plante, le lanceur sait lequel c'était
#ifdef _WIN32
        InterlockedIncrement(&testNumber);
#else
        alarm(TIMEOUT);
#endif
        double start = now();
        int state = LIST[i].run();
        double ms = now() - start;
        if(state == 0 && memLive != 0){
            snprintf(detail, sizeof(detail), "%ld bloc(s) jamais libere(s)", memLive);
            state = 1;
        }
        for(char* c = detail; *c != '\0'; c++){
            if((unsigned char)*c < 0x20) *c = ' ';   // tout tient sur une ligne
        }
        setlocale(LC_ALL, "C");
        printf("%s\t%.3f\t%s\n", state == 0 ? "OK" : state == SKIPPED ? "SKIP" : "KO", ms, detail);
        fflush(stdout);
    }
    return 0;
}

#else
//////////////////////////////////////////// LANCEUR ////////////////////////////////////////////

#ifdef _WIN32
#define EXE ".exe"
#define OPTIONS "-O2"   // pas d'AddressSanitizer avec MinGW
#define popen _popen
#define pclose _pclose
#else
#define EXE ""
#define OPTIONS "-O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
#endif
#define GREEN "\033[32m"
#define RED   "\033[31m"
#define BLUE  "\033[34m"
#define END   "\033[0m"

static char root[1000];   // dossier de cson.c
static char tmp[1000];    // dossier temporaire

// Démarre une commande : lire son affichage, puis pclose donne son code
static FILE* start(const char* format, ...){
    char command[6000], full[6100];
    va_list args;
    va_start(args, format);
    vsnprintf(command, sizeof(command), format, args);
    va_end(args);
#ifdef _WIN32
    snprintf(full, sizeof(full), "\"%s\"", command);   // cmd.exe retire les guillemets du bord
#else
    snprintf(full, sizeof(full), "%s", command);
#endif
    fflush(stdout);
    FILE* p = popen(full, "r");
    if(p == NULL){
        printf("Impossible de lancer : %s\n", command);
        exit(2);
    }
    return p;
}

// Attend la fin d'une commande. first reçoit la 1re ligne affichée ("" si rien)
static int finish(FILE* p, char* first, size_t size){
    char line[600];
    first[0] = '\0';
    while(fgets(line, sizeof(line), p) != NULL){
        if(first[0] == '\0'){
            line[strcspn(line, "\r\n")] = '\0';
            snprintf(first, size, "%s", line);
        }
    }
    return pclose(p);
}

// Texte d'un fichier sans les \r, "" s'il n'existe pas
static char* readText(const char* folder, const char* name){
    char path[2100];
    snprintf(path, sizeof(path), "%s/%s", folder, name);
    FILE* f = fopen(path, "rb");
    size_t size = 0, kept = 0, capacity = 8 << 20;
    char* text = (char*)malloc(capacity);
    if(text == NULL){
        exit(2);
    }
    if(f != NULL){
        size = fread(text, 1, capacity - 1, f);
        fclose(f);
    }
    for(size_t i = 0; i < size; i++){
        if(text[i] != '\r') text[kept++] = text[i];
    }
    text[kept] = '\0';
    return text;
}

static void writeText(const char* name, const char* text, size_t size){
    char path[2100];
    snprintf(path, sizeof(path), "%s/%s", tmp, name);
    FILE* f = fopen(path, "wb");
    if(f == NULL){
        printf("Impossible d'ecrire %s\n", path);
        exit(2);
    }
    fwrite(text, 1, size, f);
    fclose(f);
}

static void cleanUp(void){   // tmp a été créé par ce programme
    if(tmp[0] == '\0') return;
#ifdef _WIN32
    pclose(start("rmdir /s /q \"%s\"", tmp));
#else
    pclose(start("rm -rf \"%s\"", tmp));
#endif
}

static void prepareFolders(void){
    char path[1000];
#ifdef _WIN32
    if(_fullpath(path, __FILE__, sizeof(path)) == NULL) path[0] = '\0';
    for(char* c = path; *c != '\0'; c++) if(*c == '\\') *c = '/';
#else
    char* real = realpath(__FILE__, NULL);
    snprintf(path, sizeof(path), "%s", real != NULL ? real : "");
    free(real);
#endif
    for(int i = 0; i < 2; i++){   // retire « /test.c » puis « /test »
        char* slash = strrchr(path, '/');
        if(slash != NULL) *slash = '\0';
    }
    snprintf(root, sizeof(root), "%s", path);

    snprintf(path, sizeof(path), "%.900s/cson.c", root);
    FILE* f = fopen(path, "rb");
    if(f == NULL){
        printf("cson.c introuvable : lancer le programme depuis le dossier ou il a ete compile\n");
        exit(2);
    }
    fclose(f);

#ifdef _WIN32
    char base[MAX_PATH + 1];
    GetTempPathA(sizeof(base), base);
    snprintf(tmp, sizeof(tmp), "%scson_tests_%lu", base, (unsigned long)GetCurrentProcessId());
    if(!CreateDirectoryA(tmp, NULL)){
#else
    snprintf(tmp, sizeof(tmp), "/tmp/cson_tests.XXXXXX");
    if(mkdtemp(tmp) == NULL){
#endif
        printf("Impossible de creer %s\n", tmp);
        tmp[0] = '\0';
        exit(2);
    }
    atexit(cleanUp);
}

//////////////////////////////////////////// affichage ////////////////////////////////////////////

typedef struct { char name[100]; double ms; } Duration;
static struct { char name[40]; int ok, ko, skip; double ms; } sections[32];
static int nbSections = 0;
static Duration durations[400];
static int nbDurations = 0;
static char failed[400][100];
static int nbFailed = 0;

static void result(const char* section, const char* name, const char* state, double ms, const char* why){
    if(nbSections == 0 || strcmp(sections[nbSections - 1].name, section) != 0){
        printf("\n##### %s #####\n", section);
        snprintf(sections[nbSections++].name, sizeof(sections[0].name), "%s", section);
    }
    int s = nbSections - 1;
    int dots = 45 - (int)strlen(name);
    printf("%s%.*s: ", name, dots < 1 ? 1 : dots, ".............................................");
    if(strcmp(state, "SKIP") == 0){
        printf(BLUE "(skip)" END "\n");
        sections[s].skip++;
        fflush(stdout);
        return;
    }
    char full[100];
    snprintf(full, sizeof(full), "%s / %s", section, name);
    if(strcmp(state, "OK") == 0){
        printf(GREEN "OK" END " %6.0f ms\n", ms);
        sections[s].ok++;
    }else{
        printf(RED "KO" END " %6.0f ms (%s)\n", ms, why);
        sections[s].ko++;
        if(nbFailed < 400) snprintf(failed[nbFailed++], sizeof(failed[0]), "%s", full);
    }
    fflush(stdout);
    sections[s].ms += ms;
    if(nbDurations < 400){
        snprintf(durations[nbDurations].name, sizeof(durations[0].name), "%s", full);
        durations[nbDurations++].ms = ms;
    }
}

static int slower(const void* a, const void* b){
    double x = ((const Duration*)a)->ms, y = ((const Duration*)b)->ms;
    return (x < y) - (x > y);
}

//////////////////////////////////////////// tests ////////////////////////////////////////////

// Un test de compilation : OK si le code est 0 et que gcc n'a rien affiché
static void compiles(const char* name, FILE* p, double begin){
    char message[300];
    int code = finish(p, message, sizeof(message));
    result("COMPILATION", name, code == 0 && message[0] == '\0' ? "OK" : "KO", now() - begin, message);
}

static void testCompilation(double sanitizerMs){
    double begin = now();
    // les options du Makefile
    compiles("cson.c without warnings", start("gcc -Wall -Wextra -pedantic -std=c11 -O2 -c \"%s/cson.c\" -o \"%s/cson.o\" 2>&1", root, tmp), begin);

    // le bloc ```c du README qui contient main
    begin = now();
    char* readme = readText(root, "README.md");
    char* mainAt = strstr(readme, "int main(");
    char* code = NULL;
    for(char* c = readme; mainAt != NULL && (c = strstr(c, "```c\n")) != NULL && c < mainAt; c += 5){
        code = c + 5;
    }
    char* codeEnd = code != NULL ? strstr(code, "```") : NULL;
    writeText("example.c", code, codeEnd != NULL ? (size_t)(codeEnd - code) : 0);
    free(readme);
    compiles("README example without warnings", start("gcc -Wall -Wextra -pedantic -std=c11 \"-I%s\" \"%s/example.c\" \"%s/cson.o\" -o \"%s/example" EXE "\" 2>&1", root, tmp, tmp, tmp), begin);

    char unused[300];
    if(finish(start("g++ --version 2>&1"), unused, sizeof(unused)) != 0){
        result("COMPILATION", "cson.h used from C++", "SKIP", 0, "");
    }else{
        begin = now();
        const char* cpp = "#include \"cson.h\"\nint main(){\n    JsonValue v;\n    newJsonObject(&v);\n    freeValue(&v);\n    return 0;\n}\n";
        writeText("example.cpp", cpp, strlen(cpp));
        compiles("cson.h used from C++", start("g++ -Wall -Wextra \"-I%s\" \"%s/example.cpp\" \"%s/cson.o\" -o \"%s/examplecpp" EXE "\" 2>&1", root, tmp, tmp, tmp), begin);
    }

#ifdef _WIN32
    (void)sanitizerMs;
    result("COMPILATION", "Tests built with ASan and UBSan", "SKIP", 0, "");
#else
    result("COMPILATION", "Tests built with ASan and UBSan", "OK", sanitizerMs, "");
#endif
}

// Lance un programme de tests, et le relance au test suivant tant qu'il plante
static void runTests(const char* program){
    int next = 0, crashed;
    do{
        crashed = 0;
        double begin = now();
        FILE* p = start("\"%s/%s" EXE "\" \"%s\" %d 2> \"%s/stderr.txt\"", tmp, program, tmp, next, tmp);
        char line[1200], section[40] = "", name[100] = "";
        int index = -1;
        while(fgets(line, sizeof(line), p) != NULL){
            char state[8] = "", why[700] = "";
            double ms = 0;
            int read = sscanf(line, "%d\t%39[^\t]\t%99[^\t]\t%7[^\t]\t%lf\t%699[^\r\n]", &index, section, name, state, &ms, why);
            crashed = read == 3;   // le nom sans le résultat : arrêté pendant ce test
            if(read >= 5){
                result(section, name, state, ms, why);
                begin = now();
            }
        }
        int code = pclose(p);
        if(crashed){
            char why[300];
            snprintf(why, sizeof(why), "plantage ou plus de 60 s, code %d", code);
            char* errors = readText(tmp, "stderr.txt");
            char* report = strstr(errors, "runtime error: ");
            if(report == NULL) report = strstr(errors, "AddressSanitizer: ");
            if(report != NULL) snprintf(why, sizeof(why), "%.*s", (int)strcspn(report, "\n"), report);
            free(errors);
            result(section, name, "KO", now() - begin, why);
            next = index + 1;
        }else if(code != 0 || (index < 0 && next == 0)){
            result("LAUNCHER", program, "KO", 0, "le programme de tests s'est mal termine");
        }
    }while(crashed);
}

int main(void){
    double begin = now();
#ifdef _WIN32
    HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);   // couleurs dans les anciennes consoles
    DWORD mode;
    if(GetConsoleMode(console, &mode)) SetConsoleMode(console, mode | 0x0004);
#endif
    prepareFolders();

    printf("Compilation...\n");
    static const char* programs[][2] = {{"tests", OPTIONS}, {"speed", "-O2 -DSPEED"}};
    FILE* builds[2];
    int broken = 0;
    for(int i = 0; i < 2; i++){
        builds[i] = start("gcc -Wall -Wextra -std=gnu11 -DTESTS %s \"%s/test/test.c\" -lm -o \"%s/%s" EXE "\" 2>&1", programs[i][1], root, tmp, programs[i][0]);
    }
    for(int i = 0; i < 2; i++){
        char line[600];
        while(fgets(line, sizeof(line), builds[i]) != NULL) printf("%s", line);
        if(pclose(builds[i]) != 0) broken = 1;
    }
    if(broken){
        printf("La compilation a echoue\n");
        return 2;
    }
    double buildMs = now() - begin;

    testCompilation(buildMs);
    runTests("tests");
    runTests("speed");

    int ok = 0, ko = 0, skip = 0;
    double ms = 0;
    printf("\n##### SUMMARY #####\n%-18s %6s %6s %6s %6s %10s\n", "Section", "Tests", "OK", "KO", "Skip", "Time");
    for(int i = 0; i < nbSections; i++){
        printf("%-18s %6d %6d %6d %6d %8.2f s\n", sections[i].name, sections[i].ok + sections[i].ko + sections[i].skip,
               sections[i].ok, sections[i].ko, sections[i].skip, sections[i].ms / 1000);
        ok += sections[i].ok;
        ko += sections[i].ko;
        skip += sections[i].skip;
        ms += sections[i].ms;
    }
    printf("%-18s %6d %6d %6d %6d %8.2f s\n", "TOTAL", ok + ko + skip, ok, ko, skip, ms / 1000);

    printf("\nBuild time.........: %.2f s\n", buildMs / 1000);
    printf("Tests time.........: %.2f s\n", ms / 1000);
    printf("Total time.........: %.2f s\n", (now() - begin) / 1000);

    qsort(durations, (size_t)nbDurations, sizeof(Duration), slower);
    printf("\nSlowest tests:\n");
    for(int i = 0; i < 5 && i < nbDurations; i++){
        printf("  %-50s %6.0f ms\n", durations[i].name, durations[i].ms);
    }

    if(ko > 0){
        printf("\nFailed tests:\n");
        for(int i = 0; i < nbFailed; i++) printf("  " RED "%s" END "\n", failed[i]);
        printf("\n" RED "%d KO" END ", %d OK", ko, ok);
    }else{
        printf("\n" GREEN "%d tests OK" END, ok);
    }
    if(skip > 0){
#ifdef _WIN32
        printf(", " BLUE "%d skip" END " (Linux only)", skip);
#else
        printf(", " BLUE "%d skip" END " (missing on this PC)", skip);
#endif
    }
    printf("\n");
    return ko > 0;
}
#endif
