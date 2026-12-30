// Main program
//
// Reads the parameters from the configuration files,
// Sets up the hardware, communicates with the user,
// Handles errors and OS signals (TODO).
//

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>

#include <pthread.h>
#include <readline/history.h>
#include <readline/readline.h>

#include "eprTypes.h"
#include "supplement.h"
#include "fileOps.h"
#include "fieldSweep.h"
#include "gradients.h"
#include "eprInstrument.h"
#include "frqCounter.h"
#include "gtkFunctions.h"

std::atomic<EPR::status_t> eprStatus(EPR::idle);

frqCounter *eipPtr;
void *logFrequency(void *frqPtr);

FILE *fl;

void sigInt_handler(int)
{
  EPR::status_t newStatus;
  EPR::status_t currentSt = eprStatus.load(std::memory_order_relaxed);

  do {
    if (currentSt & EPR::interrupt) {
      newStatus = currentSt | EPR::quitting;
    } else {
      newStatus = currentSt | EPR::interrupt;
    }

    if (newStatus == currentSt) break;

  } while (!eprStatus.compare_exchange_weak(currentSt, newStatus,
					    std::memory_order_relaxed,
					    std::memory_order_relaxed));
}

void sigTstp_handler(int)
{
  eprStatus.fetch_or(EPR::interrupt | EPR::stopped,
		     std::memory_order_relaxed);

  signal(SIGTSTP, SIG_DFL);
}

void sigCont_handler(int)
{
  eprStatus.fetch_and(~EPR::stopped, std::memory_order_relaxed);

  signal(SIGTSTP, sigTstp_handler);
}

void sigTerm_handler(int signal)
{
  eprStatus.fetch_or(EPR::interrupt | EPR::quitting,
		     std::memory_order_relaxed);

  if (signal == SIGHUP) {
    fl = fopen("signals.log", "a");
    fprintf(fl, "DBG: SIGHUP caught!\n");
    fclose(fl);
  }
}

int readline_hook_fn()
{
  if (eprStatus.load(std::memory_order_relaxed)
      & (EPR::stopped | EPR::quitting)) {

    rl_done = 1;
  }

  return 0;
}

//==============================================================================

int main(int argc, char *argv[])
{
  FILE *file;

  char emptyStr[] = "";
  char *input = emptyStr;

  double dbl;
  size_t szt;
  char str[MAX_LENGTH];
  char fname[MAX_LENGTH];

  EPR::status_t st;
  EPR::calibrations cals;
  EPR::settings sets;

  std::vector<double> swDataGauss;
  std::vector<double> xyzGauss1cm;
  std::vector<float> syncSignal;

  EPR::experiment exp;
  int unsaved = 0;

  EPR::series ser;		// spectra series, one spectrum per page
  int unsavedSeries = 0;

//==============================================================================
//	Setup system signals and readline hook functions

  signal(SIGINT, sigInt_handler);

  signal(SIGTSTP, sigTstp_handler);
  signal(SIGCONT, sigCont_handler);

  signal(SIGTERM, sigTerm_handler);
  signal(SIGHUP, sigTerm_handler);
  signal(SIGQUIT, sigTerm_handler);

  rl_catch_signals = 0;
  rl_event_hook = readline_hook_fn;

//==============================================================================
//	Bring up hardware, load calibration data and imaging settings

  if (!getEPRCalibrations(cals)) {
    printf("\t\e[1;31mError:\e[0m cannot read file \"%s\"\n", EPR_CONSTANTS);
    return -1;
  }

  file = fopen(DEFAULT_EXP, "r");
  if (file == NULL) {
    printf("\t\e[1;31mError:\e[0m cannot read file \"%s\"\n", DEFAULT_EXP);
    return -1;
  }

  if (!loadImagingSettings(file, sets)) {
    printf("\t\e[1;35mWarning:\e[0m file \"%s\" is corrupted\n", DEFAULT_EXP);

    fclose(file);
    return -1;
  }

  fclose(file);

  if (argc > 1 && loadExperiment(argv[1], exp)) {
    sets = exp.sets;
  }
  else {
    exp.sets = sets;
  }

  eprInstrument epr(cals, eprStatus);	// may go offline
  epr.initialize(eprStatus);		// may go offline, TODO: DMA errors

  frqCounter eip;	// load ttyUSB location
  eip.open();		// open /dev/ttyUSB
  // configure Prologix USB adapter and EIP frequency counter
  eip.configure();	// sets devAvailable on success
  //  eip.flush();		// gives eip some time for configuration

  pthread_t frqThread;
  eipPtr = &eip;

//==============================================================================
//	Main loop and user interface

  while (!(eprStatus.load(std::memory_order_relaxed) & EPR::quitting)) {

    // trigPulse, n_, nCycles, nTrigs, swAdjusted, syncDelay
    auxiliarySettings(sets, cals);

    // trying to reconfigure frequency counter if needed
    if (!eip.isAvailable() && sets.cfAuto) {
      eip.configure();
    }

    if (sets.cfAuto && eip.isAvailable()) {
      eip.flush();
      dbl = eip.getFrequency();	// zero if failed

      sets.cfGauss = dbl * GSL_CONST_CGSM_PLANCKS_CONSTANT_H
	/ (G_FACTOR * GSL_CONST_CGSM_BOHR_MAGNETON);
      sets.cfGauss += sets.cfShift;
    }

    generateFieldSweep(swDataGauss, syncSignal, sets);
    generateGradients(xyzGauss1cm, sets);

    if (!(eprStatus.load(std::memory_order_relaxed) & EPR::offline)) {
      eprStatus.fetch_and(~(EPR::badparam | EPR::rlperror),
			  std::memory_order_relaxed);
      eprStatus.fetch_or(EPR::idle, std::memory_order_relaxed);
    }		// set idle if not offline

    epr.updateConfiguration(sets, eprStatus);		// may report
    epr.setCenterField(sets.cfGauss, eprStatus);	// EPR::badparam
    epr.prepAcquisition(sets, eprStatus);		//	or
    epr.primeFieldSweep(swDataGauss, syncSignal, sets, eprStatus);
    epr.armGradients(xyzGauss1cm, sets, eprStatus);	// EPR::rlperror

    st = eprStatus.load(std::memory_order_relaxed);

    if (st & EPR::offline) {
      input = readline("\e[0;37mEPR:\e[0m ");
    } else if (st & (EPR::badparam | EPR::rlperror)) {
      input = readline("\e[1;31mEPR:\e[0m ");
    } else if (st & EPR::idle) {
      input = readline("\e[1;32mEPR:\e[0m ");
    }

    if (input && *input) {
      add_history(input);
    }

    // clean interruption if arrived during readline
    eprStatus.fetch_and(~EPR::interrupt, std::memory_order_relaxed);

    if (!strcmp(input, "h") || !strcmp(input, "help")) {
      printHelp();
    }
    else if (!strcmp(input, "s") || !strcmp(input, "sets")) {
      printSets(sets);
    }
    else if (!strcmp(input, "tune")) {
      epr.disarm(eprStatus);
      gTuningMode(epr, sets, eprStatus);
    }
    //==========================================================================
    else if (!strcmp(input, "run") || !strcmp(input, "start")) {
      if (sets.cfAuto && eip.isAvailable()) {
	eip.flush();
	dbl = eip.getFrequency();	// zero if failed

	sets.cfGauss = dbl * GSL_CONST_CGSM_PLANCKS_CONSTANT_H
	  / (G_FACTOR * GSL_CONST_CGSM_BOHR_MAGNETON);
	sets.cfGauss += sets.cfShift;

	printf("\tFrequency = %.3lf MHz\tCenter field = %.3lf G\n",
	     dbl / 1.0e6, sets.cfGauss);

	epr.setCenterField(sets.cfGauss, eprStatus);
      }

      if (eprStatus.load(std::memory_order_relaxed) & EPR::idle) {
	eprStatus.fetch_and(~EPR::idle, std::memory_order_relaxed);
	eprStatus.fetch_or(EPR::running, std::memory_order_relaxed);

	eip.flush();
	pthread_create(&frqThread, NULL, &logFrequency, &exp.frq);

	epr.runAcquisition(exp.rawData, sets, exp.start, exp.end, eprStatus);
	epr.disarm(eprStatus);

	eprStatus.fetch_and(~EPR::running, std::memory_order_relaxed);
	eprStatus.fetch_or(EPR::idle, std::memory_order_relaxed);

	pthread_join(frqThread, NULL);

	exp.sets = sets;
	exp.swDataGauss = swDataGauss;
	exp.syncSignal = syncSignal;
	exp.xyzGauss1cm = xyzGauss1cm;

	checkRawData(exp.rawData);
	mergeProjections(exp.prj0, exp.rawData, sets);

	unsaved = 1;
      }
      else {
	printf("\t\e[1;35mWarning:\e[0m EPR instrument is not ready\n");
      }
    }
    //========================================================================++
    else if (!strcmp(input, "show")) {
      epr.disarm(eprStatus);
      gShowData(exp.prj0, exp.sets, eprStatus, &exp.xyzGauss1cm);
    }
    else if (!strcmp(input, "series show") || !strcmp(input, "show -s")) {
      epr.disarm(eprStatus);
      gShowSeries(ser, eprStatus);
    }
    else if (!strncmp(input, "series", 6)) {
      if (sscanf(input, "series %zu", &szt) != 1
	  || szt < 1 || szt > MAX_SPECTRA) {
	printf("\tUsage: series N  (1 <= N <= %d), or: series show\n",
	       MAX_SPECTRA);
      }
      else {
	if (sets.cfAuto && eip.isAvailable()) {
	  eip.flush();
	  dbl = eip.getFrequency();	// zero if failed

	  sets.cfGauss = dbl * GSL_CONST_CGSM_PLANCKS_CONSTANT_H
	    / (G_FACTOR * GSL_CONST_CGSM_BOHR_MAGNETON);
	  sets.cfGauss += sets.cfShift;

	  printf("\tFrequency = %.3lf MHz\tCenter field = %.3lf G\n",
		 dbl / 1.0e6, sets.cfGauss);
	}

	epr.disarm(eprStatus);
	gSeriesMode(epr, sets, szt, ser, eprStatus);

	if (!ser.t.empty()) {
	  unsavedSeries = 1;
	}
      }
    }
    else if (sscanf(input, "load %s", fname) == 1) {
      if (loadExperiment(fname, exp)) {
	sets = exp.sets;
      }
    }
    else if (!strncmp(input, "save -s", 7)) {
      if (sscanf(input, "save -s %s", fname) != 1) {
	strcpy(fname, "series");
      }

      if (saveSeries(fname, ser)) {
	unsavedSeries = 0;
      }
    }
    else if (!strncmp(input, "save -r", 7)) {
      if (sscanf(input, "save -r %s", fname) != 1) {
	strcpy(fname, "noname");
      }
      saveRawData(fname, exp);
    }
    else if (!strncmp(input, "save -a", 7)) {
      if (sscanf(input, "save -a %s", fname) != 1) {
	strcpy(fname, "noname");
      }
      saveRawData(fname, exp);

      if (saveExperiment(fname, exp)) {
	unsaved = 0;
      }
    }
    else if (!strncmp(input, "save", 4)) {
      if (sscanf(input, "save %s", fname) != 1) {
	strcpy(fname, "noname");
      }

      if (saveExperiment(fname, exp)) {
	unsaved = 0;
      }
    }
    else if (!strncmp(input, "frq", 3)) {
      if (!eip.isAvailable()) {
	eip.configure();
      }

      if (eip.isAvailable()) {
	eip.flush();
	dbl = eip.getFrequency();	// zero if failed

	printf("\tFrequency = %.3lf MHz\n", dbl / 1.0e6);
      }
    }
    else if (!strncmp(input, "cf", 2)) {
      interpretCenterField(input, sets);

      if (sets.cfAuto) {
	if (sets.cfShift == 0.0) {
	  printf("\tCenter field = %.3lf G (auto)\n", sets.cfGauss);
	}
	else if (sets.cfShift > 0.0) {
	  printf("\tCenter field = auto + %.3lf G = %.3lf G\n",
		 sets.cfShift, sets.cfGauss);
	}
	else {
	  printf("\tCenter field = auto - %.3lf G = %.3lf G\n",
		 - sets.cfShift, sets.cfGauss);
	}
      }
      else {
	printf("\tCenter field = %.3lf G\n", sets.cfGauss);
      }
    }
    else if (sscanf(input, "sw = %lf", &dbl) == 1) {
      sets.swGauss = dbl;
    }
    else if (sscanf(input, "t1 = %lf", &dbl) == 1) {
      sets.swTime = dbl;
    }
    else if (sscanf(input, "n = %lu", &szt) == 1) {
      sets.n = szt;
    }
    else if (sscanf(input, "k3 = %lu", &szt) == 1) {
      sets.k3 = szt;
    }
    else if (sscanf(input, "ns = %lu", &szt) == 1) {
      sets.nScans = szt;
    }
    else if (sscanf(input, "gr = %lf", &dbl) == 1) {
      sets.maxGr = dbl;
    }
    else if (sscanf(input, "gr = %s", str) == 1) {
      interpretGradients(str, sets);
    }
    else if (sscanf(input, "dither = %lf", &dbl) == 1) {
      sets.dither = dbl;
    }
    else if (!strcmp(input, "q") || !strcmp(input, "quit")) {
      eprStatus.fetch_or(EPR::quitting, std::memory_order_relaxed);

      if (unsaved) {
	printf("\tSaving unsaved data ...\n");
	strcpy(fname, "unsaved");
	saveExperiment(fname, exp);
      }

      if (unsavedSeries) {
	printf("\tSaving unsaved spectra series ...\n");
	saveSeries("unsaved_series", ser);
      }
    }

    epr.disarm(eprStatus);	// offline-state safe, may report EPR::rlperror

    // reset interruption if exited by SIGINT
    eprStatus.fetch_and(~EPR::interrupt, std::memory_order_relaxed);

    if (eprStatus.load(std::memory_order_relaxed) & EPR::stopped) {
	raise(SIGTSTP);
      }

    free(input);
  }

  eprStatus.fetch_and(~EPR::rlperror, std::memory_order_relaxed);
  epr.setCenterField(0.0, eprStatus);

  clear_history();

  printf("DBG: clean exit\n");

  fl = fopen("signals.log", "a");
  fprintf(fl, "DBG: Clean exit.\n");
  fclose(fl);

  return 0;
}

//==============================================================================

void *logFrequency(void *frqPtr)
{
  std::vector<double> &frq = *(static_cast<std::vector<double> *>(frqPtr));

  frq.clear();
  frq.reserve(FRQ_BUFFER);

  while ((eprStatus.load(std::memory_order_relaxed) & EPR::running) &&
	 eipPtr->isAvailable()) {
    frq.push_back(eipPtr->getFrequency());
  }

  frq.shrink_to_fit();

  return NULL;
}
