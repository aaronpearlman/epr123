// gtkFunctions.h
//
// GTK-based graphical interface for epr123
//

#include <vector>

#include "eprTypes.h"
#include "eprInstrument.h"

#define WIDTH 1024		// graph window
#define HEIGHT 768
#define FONT_SZ 16

#define PAR_WIDTH 460		// parameters window, placed left of the graph
#define PAR_HEIGHT 768
#define PAR_FONT_SZ 11

#define WIN_X 20		// screen position of the window pair
#define WIN_Y 40
#define WIN_GAP 12

void gTuningMode(eprInstrument &epr,
		 const EPR::settings &sets,
		 std::atomic<EPR::status_t> &eprStatus);

// xyzGauss1cm is optional: when given (size k3 * 3), the gradient vector
// of the displayed projection is shown in the parameters window
void gShowData(std::vector<double> &rawData, EPR::settings &sets,
	       std::atomic<EPR::status_t> &eprStatus,
	       const std::vector<double> *xyzGauss1cm = nullptr);

// acquire nSpectra (1 ... MAX_SPECTRA) single spectra into ser,
// each displayed on its own page
void gSeriesMode(eprInstrument &epr,
		 const EPR::settings &sets,
		 size_t nSpectra,
		 EPR::series &ser,
		 std::atomic<EPR::status_t> &eprStatus);

// browse a previously acquired series, one spectrum per page
void gShowSeries(EPR::series &ser,
		 std::atomic<EPR::status_t> &eprStatus);
