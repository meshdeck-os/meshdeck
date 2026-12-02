/*
 * MeshDeck (beta): compile Codec2's generated codebookd.c with its tables
 * const, so they stay in flash instead of being copied into internal RAM.
 * The generated file makes its arrays const only when __EMBEDDED__ is set;
 * defining it for this one file changes nothing else (codebook files only
 * include defines.h). Table: lsp_cbd (delta LSPs; 3200).
 * platformio.local.ini builds this wrapper instead of src/codebookd.c.
 */
#define __EMBEDDED__ 1
#include "../src/codebookd.c"
