/*
 * MeshDeck (beta): compile Codec2's generated codebook.c with its tables
 * const, so they stay in flash instead of being copied into internal RAM.
 * The generated file makes its arrays const only when __EMBEDDED__ is set;
 * defining it for this one file changes nothing else (codebook files only
 * include defines.h). Table: lsp_cb (scalar LSPs; 2400, 1600, 1300).
 * platformio.local.ini builds this wrapper instead of src/codebook.c.
 */
#define __EMBEDDED__ 1
#include "../src/codebook.c"
