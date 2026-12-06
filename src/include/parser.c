#include "SDL3/SDL.h"
#include "SDL3_image/SDL_image.h"

#include "parser.h"
#include "renderer.h"
#include "utils.h"


#define ARR_SIZE 8   // begninning array size for model and mats (must be >=2)
#define ARR_FACTOR 2 // factor when resizing


typedef enum etype { // Element Types for both OBJ and MTL
    NONE,
    // OBJ
    MATLIB,
    MAT,
    VERTEX,
    NORMAL,
    UV,
    FACE,
    // MTL
    NEWMAT,
    AMB,
    DIFF,
    SPEC,
    GLOSS,
    ATEX,
    DTEX,
    STEX,
    GTEX,
    DISS, // dissolve
    TRAN, // transparency (1 - dissolve)
} etype;

typedef struct uface { // unconverted face (could be quad)
    size_t vertices[4];
    vec3 centroid;
    int32_t uvs[4];     // int because need -1
    int32_t normals[4]; // individual normal indices
    vec3 normal;        // average of all normals
} uface;

// based on https://benhoyt.com/writings/hash-table-in-c/
typedef struct mentry {
    char *key;
    material mat;
    int32_t dex; // to be set by the obj parser
} mentry;

typedef struct mtable {
    mentry *entries;
    size_t nentries;
    size_t centries;
} mtable;


mtable *create_mtable() {
    mtable *mt = SDL_malloc(sizeof(mtable));
    if (mt == NULL) {
        SDL_OutOfMemory();
        return NULL;
    }
    mt->centries = ARR_SIZE;
    mt->nentries = 0;
    mt->entries = SDL_calloc(mt->centries, sizeof(mentry));
    if (mt->entries == NULL) {
        SDL_free(mt);
        SDL_OutOfMemory();
        return NULL;
    }
    for (size_t i = 0; i < mt->centries; i++) { mt->entries[i].dex = -1; }

    return mt;
}

void destroy_mtable(mtable *mt) {
    if (mt == NULL) { return; }
    for (size_t i = 0; i < mt->centries; i++) {
        SDL_free(mt->entries[i].key); // can free NULL
    }
    SDL_free(mt->entries);
    SDL_free(mt);
}

bool mtable_set(mtable *mt, char *key, material mat) {
    if (mt == NULL || key == NULL) { return NULL; }
    size_t i = fnv1a32(key) % mt->centries;
    while (mt->entries[i].key != NULL) { i = (i + 1) % mt->centries; }
    mt->entries[i].key = key;
    mt->entries[i].mat = mat;
    mt->nentries++;
    if (mt->nentries >= mt->centries) {
        size_t centries = mt->centries * ARR_FACTOR;
        mentry *entries = SDL_calloc(centries, sizeof(mentry));
        if (entries == NULL) {
            SDL_OutOfMemory();
            return false;
        }
        for (size_t i = 0; i < centries; i++) { entries[i].dex = -1; }
        size_t j;
        for (size_t i = 0; i < mt->centries; i++) {
            if (mt->entries[i].key == NULL) { continue; }
            j = fnv1a32(mt->entries[i].key) % centries;
            while (entries[j].key != NULL) { j = (j + 1) % centries; }
            entries[j].key = mt->entries[i].key;
            entries[j].dex = mt->entries[i].dex;
            entries[j].mat = mt->entries[i].mat;
        }
        SDL_free(mt->entries);
        mt->entries = entries;
        mt->centries = centries;
    }
    return true;
}

mentry *mtable_entry(mtable *mt, char *key) {
    if (mt == NULL || key == NULL) { return NULL; }
    size_t i = fnv1a32(key) % mt->centries;
    for (size_t j = 0; mt->entries[i].key != NULL && j < mt->centries; j++) {
        if (SDL_strcmp(mt->entries[i].key, key)) {
            i = (i + 1) % mt->centries;
        }
        else { return mt->entries + i; }
    }
    return NULL;
}

material *mtable_get(mtable *mt, char *key) {
    mentry *entry = mtable_entry(mt, key);
    if (entry == NULL) { return NULL; }
    return &entry->mat;
}

int32_t *mtable_dex(mtable *mt, char *key) {
    mentry *entry = mtable_entry(mt, key);
    if (entry == NULL) { return NULL; }
    return &entry->dex;
}


bool streq_space(const char *str1, const char *str2) {
    while (*str1 == *str2) {
        str1++;
        str2++;
        if (isempty(*str1) && isempty(*str2)) { return true; }
    }
    return false;
}


bool parse_mtl(const char *path, mtable *mt, char *dirname, size_t dirlen) {
    if (path == NULL) { return false; }
    if (mt == NULL) { return false; }
    if (dirname == NULL) { return false; }
    const char *ext = filename_lext(path);
    if (ext == NULL) {
        SDL_SetError("No filename extension");
        return false;
    }
    if (!(SDL_strcmp(ext, "mtl") == 0 || SDL_strcmp(ext, "MTL") == 0)) {
        SDL_SetError("Filename extension is not mtl or MTL");
        return false;
    }
    char imgpath[2048]; // buffer for img paths
    size_t datasize;
    char *data = SDL_LoadFile(path, &datasize);
    if (data == NULL) {
        SDL_SetError("Failed to load MTL file: %s", SDL_GetError());
        return false;
    }
    
    // PER MATERIAL
    size_t cmchars = ARR_SIZE;
    size_t nmchars = 0;
    char *mkey = SDL_malloc(sizeof(char) * cmchars);
    if (mkey == NULL) { goto oom; }
    material *mat = NULL;
    SDL_Surface *surf = NULL;    // original
    SDL_Surface *texture = NULL; // converted
    // PER ELEMENT (line)
    etype elem = NONE;
    bool cont = false;   // continue (e.g. comment, group, etc.)
    bool begun;          // finished parsing element type; now will parse elem
    size_t j = 0;        // index for array elems (resets at start)
    // PER ITEM AND MORE (parts of line)
    bool first = true;   // is first character of item
    bool end;            // if is last char of current item
    bool neg;            // if number value (see below) is negative
    uint32_t whole;      // whole part of value
    uint64_t decimal;    // decmial part of value (not power)
    int32_t dpower = -1; // power for decimal numbers
    bool eneg;           // if epower is negative
    int32_t epower = -1; // general power (for values with e in them)
    double value = 0;    // a number value (factor, exponent, etc.)
    for (size_t i = 0; i < datasize; i++) {
        if (isnewline(data[i])) {
            if (elem == NEWMAT) {
                // no capacity check because there is always >=1 available
                if (nmchars) {
                    mkey[nmchars] = '\0';
                    mtable_set(
                        mt,
                        mkey,
                        (material) {
                            .ambient = ZEROVEC3,
                            .diffuse = ZEROVEC3,
                            .specular = ZEROVEC3,
                            .glossiness = 1,
                            .transparency = 0,
                            .atexture = NULL,
                            .dtexture = NULL,
                            .stexture = NULL,
                            .gtexture = NULL,
                        }
                    );
                    mat = mtable_get(mt, mkey);
                    cmchars = ARR_SIZE;
                    nmchars = 0;
                    mkey = SDL_malloc(sizeof(char) * cmchars);
                    if (mkey == NULL) { goto oom; }
                } // key will be freed by the destroy_mtable call
            }
            else if (
                (elem == ATEX || elem == DTEX || elem == STEX || elem == GTEX)
                && dirlen < arr_sizeof(imgpath) - 2 // because i add sep and \0
            ) {
                // not putting in string parse because that also parses newmat
                if (mat == NULL) {
                    SDL_SetError("Invalid material");
                    goto invalid;
                }
                if (nmchars) {
                    mkey[nmchars] = '\0';
                    SDL_strlcpy(imgpath, dirname, arr_sizeof(imgpath));
                    imgpath[dirlen] = DIR_SEP;
                    imgpath[dirlen + 1] = '\0';
                    SDL_strlcat(imgpath, mkey, arr_sizeof(imgpath));
                    surf = IMG_Load(imgpath);
                    if (surf == NULL) {
                        SDL_SetError(
                            "Failed to load image: %s", SDL_GetError()
                        );
                        goto invalid;
                    }
                    // doesn't really matter if null so don't error check
                    texture = SDL_ConvertSurface(surf, SDL_PIXELFORMAT_RGB24);
                    SDL_DestroySurface(surf);
                    if (elem == ATEX) { mat->atexture = texture; }
                    else if (elem == DTEX) { mat->dtexture = texture; }
                    else if (elem == STEX) { mat->stexture = texture; }
                    else if (elem == GTEX) { mat->gtexture = texture; }
                }
                SDL_free(mkey);
                cmchars = ARR_SIZE;
                nmchars = 0;
                mkey = SDL_malloc(sizeof(char) * cmchars);
                if (mkey == NULL) { goto oom; }
            }
            cont = false;
            begun = false; // waits until next whitespace to be true
            j = 0;
            elem = NONE;
            first = true;
            continue;
        }
        if (SDL_isspace(data[i]) || cont) {
            first = true;
            begun = true;
            continue;
        }
        if (data[i] == '#') { // comment
            cont = true;
            continue;
        }
        if (elem == NONE) {
            if (streq_space(data + i, "newmtl")) { elem = NEWMAT; }
            else if (streq_space(data + i, "Ka")) { elem = AMB; }
            else if (streq_space(data + i, "Kd")) { elem = DIFF; }
            else if (streq_space(data + i, "Ks")) { elem = SPEC; }
            else if (streq_space(data + i, "Ns")) { elem = GLOSS; }
            else if (streq_space(data + i, "map_Ka")) { elem = ATEX; }
            else if (streq_space(data + i, "map_Kd")) { elem = DTEX; }
            else if (streq_space(data + i, "map_Ks")) { elem = STEX; }
            else if (streq_space(data + i, "map_Ns")) { elem = GTEX; }
            // maybe implement later
            else if (streq_space(data + i, "d")) { elem = DISS; }
            else if (streq_space(data + i, "Tr")) { elem = TRAN; }
            else if (streq_space(data + i, "map_d")) { cont = true; }
            else if (streq_space(data + i, "map_Tr")) { cont = true; }
            first = false;
            begun = false;
            continue;
        }
        if (!begun) { continue; } // has parsed elem, but char isn't space yet
        end = isempty(data[i + 1]) || cont; // check if is end (won't overflow)

        if (elem == NEWMAT
            || elem == ATEX || elem == DTEX || elem == STEX || elem == GTEX) {
            mkey[nmchars] = data[i];
            if (elem != NEWMAT && SDL_strchr(DIR_SEPS, data[i]) != NULL) {
                mkey[nmchars] = DIR_SEP;
            }
            nmchars++;
            if (nmchars >= cmchars) {
                cmchars *= ARR_FACTOR;
                mkey = SDL_realloc(mkey, sizeof(char) * cmchars);
                if (mkey == NULL) { goto oom; }
            }
        }
        // Floating-point Number Parsing
        else if (
            elem == AMB || elem == DIFF || elem == SPEC || elem == GLOSS
            || elem == DISS || elem == TRAN
        ) {
            if (mat == NULL) {
                SDL_SetError("Invalid material");
                goto invalid;
            }
            if (first) {
                neg = false;
                whole = 0;
                decimal = 0;
                dpower = -1;
                epower = -1;
                value = 0;
                first = false;
                if (data[i] == '-') {
                    neg = true;
                    continue;
                }
            }
            if (data[i] == '.') {
                dpower = 0;
                continue;
            }
            if (data[i] == 'e' || data[i] == 'E') {
                eneg = false;
                epower = 0;
                continue;
            }
            if (!(SDL_isdigit(data[i]) || data[i] == '-')) {
                SDL_SetError("Invalid digits received");
                goto invalid;
            }
            if (epower > -1) {
                if (data[i] == '-') {
                    eneg = true;
                    continue;
                }
                if (epower >= (SDL_MAX_SINT32 - 10) / 10) {
                    SDL_SetError("Power too high");
                    goto invalid;
                }
                epower = epower * 10 + (data[i] - '0');
            }
            else {
                if (dpower > -1) {
                    // This supports some pretty good precision
                    if (decimal < (SDL_MAX_UINT64 - 10) / 10) {
                        dpower++;
                        decimal = decimal * 10 + (data[i] - '0');
                    }
                }
                else if (whole >= (SDL_MAX_UINT32 - 10) / 10) {
                    SDL_SetError("Mantissa too high");
                    goto invalid;
                }
                else { whole = whole * 10 + (data[i] - '0'); }
            }
            if (end) {
                value = whole + decimal / SDL_pow(10, dpower);
                if (epower > -1) {
                    if (eneg) { epower = -epower; }
                    value *= SDL_pow(10, epower);
                }
                if (neg) { value = -value; }
            }
        }
        if (elem == AMB && end) {
            if (j == 0) { mat->ambient = (vec3) {value, value, value}; }
            else if (j == 1) { mat->ambient.y = value; }
            else if (j == 2) { mat->ambient.z = value; }
            j++;
        }
        else if (elem == DIFF && end) {
            if (j == 0) { mat->diffuse = (vec3) {value, value, value}; }
            else if (j == 1) { mat->diffuse.y = value; }
            else if (j == 2) { mat->diffuse.z = value; }
            j++;
        }
        else if (elem == SPEC && end) {
            if (j == 0) { mat->specular = (vec3) {value, value, value}; }
            else if (j == 1) { mat->specular.y = value; }
            else if (j == 2) { mat->specular.z = value; }
            j++;
        }
        else if (elem == GLOSS && end) { mat->glossiness = value; }
        else if (elem == DISS && end) { mat->transparency = 1 - value; }
        else if (elem == TRAN && end) { mat->transparency = value; }
    }

    // FREE UP DATA AFTER PARSING
    SDL_free(data);
    SDL_free(mkey);

    return true;

invalid:
    SDL_free(data);
    SDL_free(mkey);
    SDL_SetError("Invalid MTL data: %s", SDL_GetError());
    return false;

oom:
    SDL_free(data);
    SDL_free(mkey);
    SDL_OutOfMemory();
    return false;
}

model *parse_obj(const char *path) {
    if (path == NULL) { return NULL; }
    const char *ext = filename_lext(path);
    if (ext == NULL) {
        SDL_SetError("No filename extension");
        return NULL;
    }
    if (!(SDL_strcmp(ext, "obj") == 0 || SDL_strcmp(ext, "OBJ") == 0)) {
        SDL_SetError("Filename extension is not obj or OBJ");
        return NULL;
    }
    char *dirname = dirname_2048(path); // used for relative files
    if (dirname == NULL) {
        SDL_SetError("Path is either NULL or >=2048 characters");
        return NULL;
    }
    size_t dirlen = SDL_strlen(dirname);
    char mtlpath[2048];
    size_t datasize;
    char *data = SDL_LoadFile(path, &datasize);
    if (data == NULL) {
        SDL_SetError("Failed to load OBJ file: %s", SDL_GetError());
        return NULL;
    }
    model *mdl = SDL_malloc(sizeof(model));
    if (mdl == NULL) {
        SDL_free(data);
        SDL_OutOfMemory();
        return NULL;
    }
    
    // Model properties
    mdl->cvertices = ARR_SIZE;
    mdl->nvertices = 0;
    mdl->vertices = SDL_malloc(sizeof(vertex) * mdl->cvertices);
    if (mdl->vertices == NULL) {
        SDL_free(data);
        SDL_free(mdl);
        SDL_OutOfMemory();
        return NULL;
    }
    mdl->cnormals = ARR_SIZE;
    mdl->nnormals = 0;
    mdl->normals = SDL_malloc(sizeof(vec3) * mdl->cnormals);
    if (mdl->normals == NULL) {
        SDL_free(data);
        SDL_free(mdl->vertices);
        SDL_free(mdl);
        SDL_OutOfMemory();
        return NULL;
    }
    mdl->cuvs = ARR_SIZE;
    mdl->nuvs = 0;
    mdl->uvs = SDL_malloc(sizeof(vec2) * mdl->cuvs);
    if (mdl->uvs == NULL) {
        SDL_free(data);
        SDL_free(mdl->vertices);
        SDL_free(mdl->normals);
        SDL_free(mdl);
        SDL_OutOfMemory();
        return NULL;
    }
    mdl->cfaces = ARR_SIZE;
    mdl->nfaces = 0;
    mdl->faces = SDL_malloc(sizeof(face) * mdl->cfaces);
    if (mdl->faces == NULL) {
        SDL_free(data);
        SDL_free(mdl->vertices);
        SDL_free(mdl->normals);
        SDL_free(mdl->uvs);
        SDL_free(mdl);
        SDL_OutOfMemory();
        return NULL;
    }
    mdl->cmats = ARR_SIZE;
    mdl->nmats = 0;
    mdl->mats = SDL_malloc(sizeof(material) * mdl->cmats);
    if (mdl->mats == NULL) {
        SDL_free(data);
        SDL_free(mdl->vertices);
        SDL_free(mdl->normals);
        SDL_free(mdl->uvs);
        SDL_free(mdl->faces);
        SDL_free(mdl);
        SDL_OutOfMemory();
        return NULL;
    }
    
    // Material hash table
    mtable *mt = create_mtable();
    if (mt == NULL) {
        SDL_free(data);
        SDL_free(mdl->vertices);
        SDL_free(mdl->normals);
        SDL_free(mdl->uvs);
        SDL_free(mdl->faces);
        SDL_free(mdl->mats);
        SDL_free(mdl);
        SDL_OutOfMemory();
        return NULL;
    }

    // PER ELEMENT (line)
    etype elem = NONE;
    uface uf;
    bool cont = false; // continue (e.g. comment, group, etc.)
    bool begun;        // finished parsing element type; now will parse elem
    size_t j = 0;      // index for array elems (resets at start)
    // using two values instead of one pointer value because if mtable is 
    // expanded when parsing the one pointer value would point to nothing
    int32_t *mdex_ptr; // temporary material index pointer value 
    int32_t mdex = -1; // material index for faces
    size_t cmchars = ARR_SIZE;
    size_t nmchars = 0;
    char *mkey = SDL_malloc(sizeof(char) * cmchars);
    if (mkey == NULL) { goto oom; }
    // PER ITEM AND MORE (parts of line)
    bool first = true;   // is first character of item
    bool end;            // if is last char of current item
    bool neg;            // if number value (see below) is negative
    uint32_t whole;      // whole part of value
    uint64_t decimal;    // decmial part of value (not power)
    int32_t dpower = -1; // power for decimal numbers
    bool eneg;           // if epower is negative
    int32_t epower = -1; // general power (for vertices with e in them)
    double value = 0;    // a number value (vertices, normals, etc.)
    size_t k;            // index value
    int32_t d;           // element inDex value (faces) (int because need -1)
    for (size_t i = 0; i < datasize; i++) {
        if (isnewline(data[i])) {
            if (elem == MATLIB && dirlen < arr_sizeof(mtlpath) - 2) {
                // dirlen check because of adding sep and null term
                if (nmchars) {
                    mkey[nmchars] = '\0';
                    SDL_strlcpy(mtlpath, dirname, arr_sizeof(mtlpath));
                    mtlpath[dirlen] = DIR_SEP;
                    mtlpath[dirlen + 1] = '\0';
                    SDL_strlcat(mtlpath, mkey, arr_sizeof(mtlpath));
                    if (!parse_mtl(mtlpath, mt, dirname, dirlen)) {
                        SDL_SetError(
                            "Failed to load MTL file: %s", SDL_GetError()
                        );
                        goto invalid;
                    }
                }
                SDL_free(mkey);
                cmchars = ARR_SIZE;
                nmchars = 0;
                mkey = SDL_malloc(sizeof(char) * cmchars);
                if (mkey == NULL) { goto oom; }
            }
            if (elem == MAT) {
                if (nmchars) {
                    mkey[nmchars] = '\0';
                    mdex_ptr = mtable_dex(mt, mkey);
                    if (mdex_ptr == NULL) {
                        SDL_SetError("Invalid material received");
                        goto invalid;
                    }
                    mdex = *mdex_ptr;
                    if (mdex == -1) {
                        mdex = mdl->nmats;
                        *mdex_ptr = mdex;
                        // won't equal NULL since we have the dex check
                        mdl->mats[mdl->nmats] = *mtable_get(mt, mkey);
                        mdl->nmats++;
                        if (mdl->nmats >= mdl->cmats) {
                            mdl->mats = SDL_realloc(
                                mdl->mats,
                                sizeof(material) * mdl->cmats * ARR_FACTOR
                            );
                            if (mdl->mats == NULL) { goto oom; }
                            mdl->cmats *= ARR_FACTOR;
                        }
                    }
                }
                SDL_free(mkey);
                cmchars = ARR_SIZE;
                nmchars = 0;
                mkey = SDL_malloc(sizeof(char) * cmchars);
                if (mkey == NULL) { goto oom; }
            }
            cont = false;
            begun = false; // waits until next whitespace to be true
            j = 0;
            elem = NONE;
            first = true;
            continue;
        }
        if (SDL_isspace(data[i]) || cont) {
            first = true;
            begun = true;
            continue;
        }
        if (data[i] == '#') { // comment
            cont = true;
            continue;
        }
        if (elem == NONE) {
            if (streq_space(data + i, "g")) { cont = true; }
            else if (streq_space(data + i, "o")) { cont = true; }
            else if (streq_space(data + i, "mtllib")) { elem = MATLIB; }
            else if (streq_space(data + i, "usemtl")) { elem = MAT; }
            else if (streq_space(data + i, "v")) { elem = VERTEX; }
            else if (streq_space(data + i, "vn")) { elem = NORMAL; }
            else if (streq_space(data + i, "vt")) { elem = UV; }
            else if (streq_space(data + i, "f")) { elem = FACE; }
            // maybe implement later
            else if (streq_space(data + i, "s")) { cont = true; }
            first = false; // fixes leading spaces
            begun = false;
            continue;
        }
        if (!begun) { continue; } // has parsed elem, but char isn't space yet
        end = isempty(data[i + 1]) || cont; // check if is end (won't overflow)
        // Floating-point Number Parsing
        if (elem == VERTEX || elem == NORMAL || elem == UV) {
            if (first) {
                neg = false;
                whole = 0;
                decimal = 0;
                dpower = -1;
                epower = -1;
                value = 0;
                first = false;
                if (data[i] == '-') {
                    neg = true;
                    continue;
                }
            }
            if (data[i] == '.') {
                dpower = 0;
                continue;
            }
            if (data[i] == 'e' || data[i] == 'E') {
                eneg = false;
                epower = 0;
                continue;
            }
            if ((data[i] == '-' && end)
                || !(SDL_isdigit(data[i]) || data[i] == '-')) {
                SDL_SetError("Invalid digits received");
                goto invalid;
            }
            if (epower > -1) {
                if (data[i] == '-') {
                    eneg = true;
                    continue;
                }
                if (epower >= (SDL_MAX_SINT32 - 10) / 10) {
                    SDL_SetError("Power too high");
                    goto invalid;
                }
                epower = epower * 10 + (data[i] - '0');
            }
            else {
                if (dpower > -1) {
                    // This supports some pretty good precision
                    if (decimal < (SDL_MAX_UINT64 - 10) / 10) {
                        dpower++;
                        decimal = decimal * 10 + (data[i] - '0');
                    }
                }
                else if (whole >= (SDL_MAX_UINT32 - 10) / 10) {
                    SDL_SetError("Mantissa too high");
                    goto invalid;
                }
                else { whole = whole * 10 + (data[i] - '0'); }
            }
            if (end) {
                value = whole + decimal / SDL_pow(10, dpower);
                if (epower > -1) {
                    if (eneg) { epower = -epower; }
                    value *= SDL_pow(10, epower);
                }
                if (neg) { value = -value; }
            }
        }
        else if (elem == MATLIB || elem == MAT) {
            mkey[nmchars] = data[i];
            if (elem == MATLIB && SDL_strchr(DIR_SEPS, data[i]) != NULL) {
                mkey[nmchars] = DIR_SEP;
            }
            nmchars++;
            if (nmchars >= cmchars) {
                cmchars *= ARR_FACTOR;
                mkey = SDL_realloc(mkey, sizeof(char) * cmchars);
                if (mkey == NULL) { goto oom; }
            }
        }
        if (elem == VERTEX && end) { // don't need to initialize item in array
            if (j == 0) { mdl->vertices[mdl->nvertices].vec.x = value; }
            else if (j == 1) { mdl->vertices[mdl->nvertices].vec.y = value; }
            else if (j == 2) {
                mdl->vertices[mdl->nvertices].normal = ZEROVEC3;
                mdl->vertices[mdl->nvertices].vec.z = value;
                mdl->nvertices++;
                if (mdl->nvertices >= mdl->cvertices) {
                    mdl->vertices = SDL_realloc(
                        mdl->vertices,
                        sizeof(vertex) * mdl->cvertices * ARR_FACTOR
                    );
                    if (mdl->vertices == NULL) { goto oom; }
                    mdl->cvertices *= ARR_FACTOR;
                }
            }
            // w is scaling divisor
            else if (j == 3) {
                vec3_div_ip(&mdl->vertices[mdl->nvertices - 1].vec, value);
            }
            j++;
        }
        else if (elem == NORMAL && end) {
            if (j == 0) { mdl->normals[mdl->nnormals].x = value; }
            else if (j == 1) { mdl->normals[mdl->nnormals].y = value; }
            else if (j == 2) {
                mdl->normals[mdl->nnormals].z = value;
                // .obj doesn't guarantee normalized
                if (!vec3_iszero(mdl->normals[mdl->nnormals])) {
                    vec3_unit_ip(mdl->normals + mdl->nnormals);
                }
                mdl->nnormals++;
                if (mdl->nnormals >= mdl->cnormals) {
                    mdl->normals = SDL_realloc(
                        mdl->normals, sizeof(vec3) * mdl->cnormals * ARR_FACTOR
                    );
                    if (mdl->normals == NULL) { goto oom; }
                    mdl->cnormals *= ARR_FACTOR;
                }
            }
            j++;
        }
        else if (elem == UV && end) {
            if (j == 0) {
                mdl->uvs[mdl->nuvs].x = value;
                mdl->uvs[mdl->nuvs].y = 0; // y is optional (default 0)
                mdl->nuvs++; // y is optional, so incrementing here
                if (mdl->nuvs >= mdl->cuvs) {
                    mdl->uvs = SDL_realloc(
                        mdl->uvs, sizeof(vec2) * mdl->cuvs * ARR_FACTOR
                    );
                    if (mdl->uvs == NULL) { goto oom; }
                    mdl->cuvs *= ARR_FACTOR;
                }
            }
            // -1 because nuvs was incremented
            else if (j == 1) { mdl->uvs[mdl->nuvs - 1].y = value; }
            j++;
        }
        else if (elem == FACE) {
            // not checking this caused a segfault
            // that took >1MONTH to debug
            if (j > 3) { continue; } 
            if (first) {
                k = 0;
                d = 0;
                uf.uvs[j] = -1;
                uf.normals[j] = -1;
                first = false;
            }
            if (data[i] == '/') {
                if (k == 0) {
                    d = d >= 0 ? d - 1 : (int32_t) mdl->nvertices + d;
                    if (d < 0 || d >= (int32_t) mdl->nvertices) {
                        SDL_SetError("Invalid vertex index received");
                        goto invalid;
                    }
                    uf.vertices[j] = d;
                }
                else if (k == 1) {
                    d = d >= 0 ? d - 1 : (int32_t) mdl->nuvs + d;
                    // avoid negative and postive size_t comparison stuff
                    if (d < -1 || d >= (int32_t) mdl->nuvs) {
                        SDL_SetError("Invalid UV index received");
                        goto invalid;
                    }
                    uf.uvs[j] = d;
                }
                k++; // only need to increment in this if statement
                d = 0;
                continue;
            }
            if (!SDL_isdigit(data[i])) {
                SDL_SetError("Invalid digits received");
                goto invalid;
            }
            if (d >= (SDL_MAX_SINT32 - 10) / 10) {
                SDL_SetError("Index too high");
                goto invalid;
            }
            d = d * 10 + (data[i] - '0');
            if (end) {
                // repeated; not sure if there is better way
                if (k == 0) {
                    d = d >= 0 ? d - 1 : (int32_t) mdl->nvertices + d;
                    if (d < 0 || d >= (int32_t) mdl->nvertices) {
                        SDL_SetError("Invalid vertex index received");
                        goto invalid;
                    }
                    uf.vertices[j] = d;
                }
                else if (k == 1) {
                    d = d >= 0 ? d - 1 : (int32_t) mdl->nuvs + d;
                    if (d < -1 || d >= (int32_t) mdl->nuvs) {
                        SDL_SetError("Invalid UV index received");
                        goto invalid;
                    }
                    uf.uvs[j] = d;
                }
                else if (k == 2) {
                    d = d >= 0 ? d - 1 : (int32_t) mdl->nnormals + d;
                    if (d < -1 || d >= (int32_t) mdl->nnormals) {
                        SDL_SetError("Invalid normal index received");
                        goto invalid;
                    }
                    uf.normals[j] = d;
                }
                else { continue; } // ignore anything else
                if (j == 2) {
                    mdl->faces[mdl->nfaces].centroid = vec3_add(vec3_add(
                        mdl->vertices[uf.vertices[0]].vec,
                        mdl->vertices[uf.vertices[1]].vec),
                        mdl->vertices[uf.vertices[2]].vec
                    );
                    vec3_div_ip(&mdl->faces[mdl->nfaces].centroid, 3);
                    // repurposing k
                    mdl->faces[mdl->nfaces].normal = ZEROVEC3;
                    k = 0;
                    for (size_t l = 0; l < 3; l++) {
                        if (uf.normals[l] == -1) { continue; }
                        vec3_add_ip(
                            &mdl->faces[mdl->nfaces].normal,
                            mdl->normals[uf.normals[l]]
                        );
                        k++;
                    }
                    // ^ don't need to divide by j because normalizing anyway
                    if (k < 3) { // calculate normal vector using cross product
                        vec3 term1 = vec3_sub(
                            mdl->vertices[uf.vertices[1]].vec,
                            mdl->vertices[uf.vertices[0]].vec
                        );
                        vec3 term2 = vec3_sub(
                            mdl->vertices[uf.vertices[2]].vec,
                            mdl->vertices[uf.vertices[1]].vec
                        );
                        uf.normal = vec3_cross(term1, term2);
                        if (!vec3_iszero(uf.normal)) {
                            vec3_unit_ip(&uf.normal);
                        }
                        mdl->faces[mdl->nfaces].normal = uf.normal;
                        for (size_t l = 0; l < 3; l++) {
                            vec3_add_ip(
                                &mdl->vertices[uf.vertices[l]].normal,
                                uf.normal
                            );
                        }
                    }
                    else if (!vec3_iszero(mdl->faces[mdl->nfaces].normal)) {
                        vec3_unit_ip(&mdl->faces[mdl->nfaces].normal);
                    }
                    mdl->faces[mdl->nfaces].vertices[0] = uf.vertices[0];
                    mdl->faces[mdl->nfaces].vertices[1] = uf.vertices[1];
                    mdl->faces[mdl->nfaces].vertices[2] = uf.vertices[2];
                    mdl->faces[mdl->nfaces].uvs[0] = uf.uvs[0];
                    mdl->faces[mdl->nfaces].uvs[1] = uf.uvs[1];
                    mdl->faces[mdl->nfaces].uvs[2] = uf.uvs[2];
                    mdl->faces[mdl->nfaces].normals[0] = uf.normals[0];
                    mdl->faces[mdl->nfaces].normals[1] = uf.normals[1];
                    mdl->faces[mdl->nfaces].normals[2] = uf.normals[2];
                    mdl->faces[mdl->nfaces].mat = mdex;
                    mdl->nfaces++;
                    if (mdl->nfaces >= mdl->cfaces) {
                        mdl->faces = SDL_realloc(
                            mdl->faces,
                            sizeof(face) * mdl->cfaces * ARR_FACTOR
                        );
                        if (mdl->faces == NULL) { goto oom; }
                        mdl->cfaces *= ARR_FACTOR;
                    }
                }
                // quadrilateral splitting (only works with convex quads)
                // split into 012 and 230
                else if (j == 3) {
                    uf.centroid = vec3_add(vec3_add(vec3_add(
                        mdl->vertices[uf.vertices[0]].vec,
                        mdl->vertices[uf.vertices[1]].vec),
                        mdl->vertices[uf.vertices[2]].vec),
                        mdl->vertices[uf.vertices[3]].vec
                    );
                    vec3_div_ip(&uf.centroid, 4);
                    // copy the normal in case j is 0
                    vec3 normal = uf.normal;
                    uf.normal = ZEROVEC3;
                    k = 0;
                    for (size_t l = 0; l < 4; l++) {
                        if (uf.normals[l] == -1) { continue; }
                        vec3_add_ip(
                            &uf.normal, mdl->normals[uf.normals[l]]
                        );
                        k++;
                    }
                    if (k < 3) {
                        vec3 term1 = vec3_sub(
                            mdl->vertices[uf.vertices[3]].vec,
                            mdl->vertices[uf.vertices[2]].vec
                        );
                        vec3 term2 = vec3_sub(
                            mdl->vertices[uf.vertices[0]].vec,
                            mdl->vertices[uf.vertices[3]].vec
                        );
                        // average both cross product normals
                        uf.normal = vec3_cross(term1, term2);
                        if (!vec3_iszero(uf.normal)) {
                            vec3_unit_ip(&uf.normal);
                        }
                        vec3_add_ip(&uf.normal, normal);
                        if (!vec3_iszero(uf.normal)) {
                            vec3_unit_ip(&uf.normal);
                        }
                        for (size_t l = 0; l < 3; l++) {
                            vec3_sub_ip( // remove old normal from overall
                                &mdl->vertices[uf.vertices[l]].normal,
                                normal
                            );
                        }
                        for (size_t l = 0; l < 4; l++) {
                            vec3_add_ip(
                                &mdl->vertices[uf.vertices[l]].normal,
                                uf.normal
                            );
                        }
                    }
                    else if (!vec3_iszero(uf.normal)) {
                        vec3_unit_ip(&uf.normal);
                    }
                    mdl->faces[mdl->nfaces - 1].centroid = uf.centroid;
                    mdl->faces[mdl->nfaces - 1].normal = uf.normal;
                    mdl->faces[mdl->nfaces].centroid = uf.centroid;
                    mdl->faces[mdl->nfaces].normal = uf.normal;
                    mdl->faces[mdl->nfaces].vertices[0] = uf.vertices[2];
                    mdl->faces[mdl->nfaces].vertices[1] = uf.vertices[3];
                    mdl->faces[mdl->nfaces].vertices[2] = uf.vertices[0];
                    mdl->faces[mdl->nfaces].uvs[0] = uf.uvs[2];
                    mdl->faces[mdl->nfaces].uvs[1] = uf.uvs[3];
                    mdl->faces[mdl->nfaces].uvs[2] = uf.uvs[0];
                    mdl->faces[mdl->nfaces].normals[0] = uf.normals[2];
                    mdl->faces[mdl->nfaces].normals[1] = uf.normals[3];
                    mdl->faces[mdl->nfaces].normals[2] = uf.normals[0];
                    mdl->faces[mdl->nfaces].mat = mdex;
                    mdl->nfaces++;
                    if (mdl->nfaces >= mdl->cfaces) {
                        mdl->faces = SDL_realloc(
                            mdl->faces,
                            sizeof(face) * mdl->cfaces * ARR_FACTOR
                        );
                        if (mdl->faces == NULL) { goto oom; }
                        mdl->cfaces *= ARR_FACTOR;
                    }
                }
                j++;
            }
        }
    }
    // normalize all vertex normals
    for (size_t i = 0; i < mdl->nvertices; i++) {
        if (!vec3_iszero(mdl->vertices[i].normal)) {
            vec3_unit_ip(&mdl->vertices[i].normal);
        }
    }

    // Reverse z-direction because of .OBJ coordinate system
    for (size_t i = 0; i < mdl->nvertices; i++) {
        mdl->vertices[i].vec.z = -mdl->vertices[i].vec.z;
        mdl->vertices[i].normal.z = -mdl->vertices[i].normal.z;
    }
    for (size_t i = 0; i < mdl->nnormals; i++) {
        mdl->normals[i].z = -mdl->normals[i].z;
    }
    // cache
    size_t vertex;
    int32_t uv;
    int32_t normal;
    for (size_t i = 0; i < mdl->nfaces; i++) {
        mdl->faces[i].centroid.z = -mdl->faces[i].centroid.z;
        mdl->faces[i].normal.z = -mdl->faces[i].normal.z;
        // reverse order because renderer expects specific order
        vertex = mdl->faces[i].vertices[0];
        uv = mdl->faces[i].uvs[0];
        normal = mdl->faces[i].normals[0];
        mdl->faces[i].vertices[0] = mdl->faces[i].vertices[2];
        mdl->faces[i].vertices[2] = vertex;
        mdl->faces[i].uvs[0] = mdl->faces[i].uvs[2];
        mdl->faces[i].uvs[2] = uv;
        mdl->faces[i].normals[0] = mdl->faces[i].normals[2];
        mdl->faces[i].normals[2] = normal;
    }

    // FREE UP DATA AFTER PARSING
    SDL_free(data);
    SDL_free(mkey);
    destroy_mtable(mt);

    return mdl;

invalid:
    SDL_free(data);
    SDL_free(mdl->vertices);
    SDL_free(mdl->normals);
    SDL_free(mdl->uvs);
    SDL_free(mdl->faces);
    SDL_free(mdl->mats);
    SDL_free(mdl);
    SDL_free(mkey);
    destroy_mtable(mt);
    SDL_SetError("Invalid OBJ data: %s", SDL_GetError());
    return NULL;

oom:
    SDL_free(data);
    SDL_free(mdl->vertices);
    SDL_free(mdl->normals);
    SDL_free(mdl->uvs);
    SDL_free(mdl->faces);
    SDL_free(mdl->mats);
    SDL_free(mdl);
    SDL_free(mkey);
    destroy_mtable(mt);
    SDL_OutOfMemory();
    return NULL;
}

