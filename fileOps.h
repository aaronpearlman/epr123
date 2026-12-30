// fileOps.h
//
// File operations, save and load EPR experiment
//

#include "eprTypes.h"

int saveExperiment(const char *fileName, EPR::experiment &exp);

int loadExperiment(const char *fileName, EPR::experiment &exp);

void saveRawData(const char *fileName, EPR::experiment &exp);

int genDescription(char *expDsc, EPR::experiment &exp);

// series of spectra as text: header, then field_G and one column per spectrum
int saveSeries(const char *fileName, EPR::series &ser);
