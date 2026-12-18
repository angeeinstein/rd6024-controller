#pragma once

// Project token embedded in every rd6024-controller build. Before an uploaded or downloaded image
// is activated, the OTA core checks that the image contains this exact byte sequence (also when it
// straddles two chunks) and rejects it otherwise: "not an RD6024 controller build". So a valid
// image of another project (VibraShock, can-tool, ...) cannot be flashed here by mistake.
//
// This is obscurity, NOT security: the token is plain text in every .bin and in this public
// repository. It stops accidents, not an attacker; that would need Secure Boot signing (PLAN 9.1).
// A USB flash never checks it, so a wrong token can never lock a device out.
//
// Changing it makes every older build "foreign" to newer ones and the other way round, so keep it.
// Set to "" to disable the check.
#define OTA_UPDATE_TOKEN "RDC1-8e338b1121e7e9ca3f1ccea64c28ed39a88c1beb"
