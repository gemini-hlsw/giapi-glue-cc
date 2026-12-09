/**
 * Simulates the SCORPIO side of an observation. APPLY for SCO:* keys is
 * printed and completes after 5 s. For each OBSERVE START it copies a sample
 * FITS file to the DHS science data path under the data label sent by GMP,
 * posts the observation events and reports completion.
 *
 * GDS open/keywords/close are left to the sequence executor, as in the real
 * system. Requires GMP running on gmp.hostname.
 */

#include <atomic>
#include <fstream>
#include <iostream>
#include <signal.h>
#include <string>
#include <thread>
#include <vector>

#include <decaf/util/concurrent/CountDownLatch.h>
#include <decaf/util/concurrent/TimeUnit.h>

#include <giapi/CommandUtil.h>
#include <giapi/Configuration.h>
#include <giapi/DataUtil.h>
#include <giapi/HandlerResponse.h>
#include <giapi/SequenceCommandHandler.h>
#include <giapi/ServicesUtil.h>
#include <giapi/giapi.h>
#include <giapi/giapiexcept.h>

using namespace giapi;
using namespace giapi::command;
using namespace std;

static const char *SAMPLE_FILE = "S20110427-01.fits";

static decaf::util::concurrent::CountDownLatch endLock(1);

static string fileNameFor(const string &dataLabel) {
    const string ext = ".fits";
    bool hasExt = dataLabel.size() >= ext.size()
                  && dataLabel.compare(dataLabel.size() - ext.size(), ext.size(), ext) == 0;
    return hasExt ? dataLabel : dataLabel + ext;
}

// Returns an empty string on success, otherwise the error message
static string copyDataFile(const string &dataLabel) {
    string dataLocation = ServicesUtil::getProperty("DHS_SCIENCE_DATA_PATH", 1000);
    if (dataLocation.empty()) {
        return "GMP did not return DHS_SCIENCE_DATA_PATH";
    }
    string newLocation = dataLocation + "/" + fileNameFor(dataLabel);

    ifstream in(SAMPLE_FILE, ifstream::binary);
    if (!in) {
        return string("Cannot read sample file ") + SAMPLE_FILE;
    }
    ofstream out(newLocation.c_str(), ofstream::binary);
    if (!out) {
        // In Docker the DHS path is on the host and must be mounted at the same path
        return "Cannot write " + newLocation + ". Does the DHS science data path exist here?";
    }
    out << in.rdbuf();
    cout << "Copied " << SAMPLE_FILE << " to " << newLocation << endl;
    return "";
}

static void postEvent(data::ObservationEvent eventType, int delayMs, const string &dataLabel) {
    cout << "POST " << eventType << endl;
    if (DataUtil::postObservationEvent(eventType, dataLabel) == status::ERROR) {
        cerr << "ERROR posting " << eventType << endl;
    }
    decaf::util::concurrent::TimeUnit::MILLISECONDS.sleep(delayMs);
}

static void observe(ActionId id, const string &dataLabel) {
    pHandlerResponse response;
    try {
        cout << "Observing " << dataLabel << endl;
        postEvent(data::OBS_PREP, 400, dataLabel);
        postEvent(data::OBS_START_ACQ, 3000, dataLabel);
        postEvent(data::OBS_END_ACQ, 200, dataLabel);
        postEvent(data::OBS_START_READOUT, 1, dataLabel);
        postEvent(data::OBS_END_READOUT, 1, dataLabel);
        postEvent(data::OBS_START_DSET_WRITE, 200, dataLabel);
        string error = copyDataFile(dataLabel);
        if (error.empty()) {
            postEvent(data::OBS_END_DSET_WRITE, 1, dataLabel);
            response = HandlerResponse::create(HandlerResponse::COMPLETED);
        } else {
            cerr << error << endl;
            response = HandlerResponse::createError(error);
        }
    } catch (std::exception &e) {
        // Includes GIAPI timeouts, e.g. GMP not answering the data path request
        cerr << "Observation " << dataLabel << " failed: " << e.what() << endl;
        response = HandlerResponse::createError(e.what());
    }
    try {
        CommandUtil::postCompletionInfo(id, response);
        cout << "Observation " << dataLabel << " done" << endl;
    } catch (std::exception &e) {
        cerr << "Could not post completion for " << dataLabel << ": " << e.what() << endl;
    }
}

class ScorpioObserveHandler : public SequenceCommandHandler {
public:
    static pSequenceCommandHandler create() {
        return pSequenceCommandHandler(new ScorpioObserveHandler());
    }

    virtual pHandlerResponse handle(ActionId id, SequenceCommand sequenceCommand,
                                    Activity activity, pConfiguration config) {
        if (activity == PRESET || activity == CANCEL) {
            return HandlerResponse::create(HandlerResponse::ACCEPTED);
        }

        string dataLabel = config ? config->getValue(Configuration::DATA_LABEL) : "";
        if (dataLabel.empty()) {
            return HandlerResponse::createError("OBSERVE without a DATA_LABEL");
        }
        if (busy.exchange(true)) {
            return HandlerResponse::createError("An observation is already in progress");
        }

        if (worker.joinable()) {
            worker.join();
        }
        worker = thread([this, id, dataLabel]() {
            observe(id, dataLabel);
            busy = false;
        });
        return HandlerResponse::create(HandlerResponse::STARTED);
    }

    virtual ~ScorpioObserveHandler() {
        if (worker.joinable()) {
            worker.join();
        }
    }

private:
    ScorpioObserveHandler() : busy(false) {}

    atomic<bool> busy;
    thread worker;
};

// GMP routes every APPLY key under SCO: (e.g. SCO:CC:ADC.jointPrism) here
class ScorpioApplyHandler : public SequenceCommandHandler {
public:
    static pSequenceCommandHandler create() {
        return pSequenceCommandHandler(new ScorpioApplyHandler());
    }

    virtual pHandlerResponse handle(ActionId id, SequenceCommand sequenceCommand,
                                    Activity activity, pConfiguration config) {
        cout << "APPLY " << (activity == PRESET ? "PRESET" : "START") << " id " << id << endl;
        if (config) {
            for (const string &key : config->getKeys()) {
                cout << "  " << key << " = " << config->getValue(key) << endl;
            }
        }
        if (activity == PRESET) {
            return HandlerResponse::create(HandlerResponse::ACCEPTED);
        }

        // GMP waits only ~1 s for the reply, so the 5 s of work is reported as a completion
        workers.emplace_back([id]() {
            decaf::util::concurrent::TimeUnit::SECONDS.sleep(5);
            try {
                CommandUtil::postCompletionInfo(id, HandlerResponse::create(HandlerResponse::COMPLETED));
                cout << "APPLY id " << id << " completed" << endl;
            } catch (std::exception &e) {
                cerr << "Could not post completion for APPLY id " << id << ": " << e.what() << endl;
            }
        });
        return HandlerResponse::create(HandlerResponse::STARTED);
    }

    virtual ~ScorpioApplyHandler() {
        for (thread &t : workers) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

private:
    ScorpioApplyHandler() {}

    vector<thread> workers;
};

static void terminate(int signal) {
    cout << "Exiting... " << endl;
    endLock.countDown();
}

int main(int argc, char **argv) {
    signal(SIGABRT, terminate);
    signal(SIGTERM, terminate);
    signal(SIGINT, terminate);

    try {
        cout << "Starting SCORPIO Observation Simulator, waiting for APPLY and OBSERVE" << endl;
        pSequenceCommandHandler applyHandler = ScorpioApplyHandler::create();
        CommandUtil::subscribeApply("SCO", SET_PRESET_START, applyHandler);
        pSequenceCommandHandler handler = ScorpioObserveHandler::create();
        CommandUtil::subscribeSequenceCommand(OBSERVE, SET_PRESET_START_CANCEL, handler);
        endLock.await();
    } catch (GmpException &e) {
        cerr << e.getMessage() << ". Is the GMP up?" << endl;
        return 1;
    }
    return 0;
}
