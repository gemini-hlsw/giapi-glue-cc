/**
 * Simulates the SCORPIO side of an observation. APPLY for SCO:* keys is
 * printed, remembered and completes after 5 s. The four visible detectors
 * (g, r, z, i) take their settings in pairs, from VIS_gr and VIS_zi. For each
 * OBSERVE START every detector enabled by the last APPLY runs integrationCount
 * integrations of intTime ms. Each integration copies the sample FITS file of
 * its detector to the DHS science data path as <label>_<nnn> and posts the
 * observation events of that file. Detectors run at the same time and share
 * the file numbering. Before the first event of a file its name is published
 * in the fileName status of its detector.
 *
 * GDS open/keywords/close are left to the sequence executor, as in the real
 * system. Requires GMP running on gmp.hostname.
 */

#include <atomic>
#include <fstream>
#include <cstdio>
#include <iostream>
#include <map>
#include <mutex>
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
#include <giapi/StatusUtil.h>
#include <giapi/giapi.h>
#include <giapi/giapiexcept.h>

using namespace giapi;
using namespace giapi::command;
using namespace std;

struct Detector {
    string name;
    string settings;
    string sampleFile;
};

static const string GR_SAMPLE = "test-042_STANDARD_VISVis19_36_27_S20261113S0001_002.fits";
static const string ZI_SAMPLE = "test-042_STANDARD_VISVis19_36_27_S20261113S0001_001.fits";

static const vector<Detector> DETECTORS = {
    {"VIS_g", "VIS_gr", GR_SAMPLE},
    {"VIS_r", "VIS_gr", GR_SAMPLE},
    {"VIS_z", "VIS_zi", ZI_SAMPLE},
    {"VIS_i", "VIS_zi", ZI_SAMPLE}
};

struct Run {
    const Detector *detector;
    long intTimeMs;
    int count;
};

static mutex appliedMutex;
static map<string, string> applied;

// The JMS session behind DataUtil must not be used from two threads at once
static mutex postMutex;

static decaf::util::concurrent::CountDownLatch endLock(1);

static string appliedValue(const string &key) {
    lock_guard<mutex> lock(appliedMutex);
    map<string, string>::const_iterator it = applied.find(key);
    return it == applied.end() ? "" : it->second;
}

// GDS reads the file under the exact name sent in the events and writes <name>.fits
static string fileNameFor(const string &dataLabel, int fileNumber) {
    const string ext = ".fits";
    bool hasExt = dataLabel.size() >= ext.size()
                  && dataLabel.compare(dataLabel.size() - ext.size(), ext.size(), ext) == 0;
    string base = hasExt ? dataLabel.substr(0, dataLabel.size() - ext.size()) : dataLabel;
    char number[8];
    snprintf(number, sizeof(number), "%03d", fileNumber);
    return base + "_" + number;
}

// Returns an empty string on success, otherwise the error message
static string copyDataFile(const string &dataLocation, const string &sampleFile, const string &fileName) {
    string newLocation = dataLocation + "/" + fileName;

    ifstream in(sampleFile.c_str(), ifstream::binary);
    if (!in) {
        return "Cannot read sample file " + sampleFile;
    }
    ofstream out(newLocation.c_str(), ofstream::binary);
    if (!out) {
        // In Docker the DHS path is on the host and must be mounted at the same path
        return "Cannot write " + newLocation + ". Does the DHS science data path exist here?";
    }
    out << in.rdbuf();
    cout << "Copied " << sampleFile << " to " << newLocation << endl;
    return "";
}

static const char *eventName(data::ObservationEvent eventType) {
    switch (eventType) {
    case data::OBS_PREP: return "OBS_PREP";
    case data::OBS_START_ACQ: return "OBS_START_ACQ";
    case data::OBS_END_ACQ: return "OBS_END_ACQ";
    case data::OBS_START_READOUT: return "OBS_START_READOUT";
    case data::OBS_END_READOUT: return "OBS_END_READOUT";
    case data::OBS_START_DSET_WRITE: return "OBS_START_DSET_WRITE";
    case data::OBS_END_DSET_WRITE: return "OBS_END_DSET_WRITE";
    default: return "UNKNOWN";
    }
}

static void postEvent(data::ObservationEvent eventType, long delayMs, const string &dataLabel,
                      const string &fileName, const string &detector) {
    {
        lock_guard<mutex> lock(postMutex);
        cout << "POST " << eventName(eventType) << " file " << fileName << " detector " << detector << endl;
        if (DataUtil::postObservationEvent(eventType, dataLabel, fileName) == status::ERROR) {
            cerr << "ERROR posting " << eventName(eventType) << " file " << fileName
                 << " detector " << detector << endl;
        }
    }
    decaf::util::concurrent::TimeUnit::MILLISECONDS.sleep(delayMs);
}

static string fileNameStatus(const Detector &detector) {
    return "SCO:DC:" + detector.name + ".fileName";
}

static void postFileName(const Detector &detector, const string &fileName) {
    string name = fileNameStatus(detector);
    lock_guard<mutex> lock(postMutex);
    cout << "STATUS " << name << " = " << fileName << endl;
    // Clearing first marks the item changed, so a repeated file name is still posted
    if (StatusUtil::setValueAsString(name, "") == status::ERROR
        || StatusUtil::setValueAsString(name, fileName) == status::ERROR
        || StatusUtil::postStatus(name) == status::ERROR) {
        cerr << "ERROR publishing " << name << " = " << fileName << endl;
    }
}

// Returns an empty string on success, otherwise the error message
static string integrate(const Run &run, const string &dataLocation, const string &dataLabel,
                        atomic<int> &fileNumber) {
    try {
        for (int n = 1; n <= run.count; n++) {
            string fileName = fileNameFor(dataLabel, ++fileNumber);
            const string &detector = run.detector->name;
            postFileName(*run.detector, fileName);
            postEvent(data::OBS_PREP, 400, dataLabel, fileName, detector);
            postEvent(data::OBS_START_ACQ, run.intTimeMs, dataLabel, fileName, detector);
            postEvent(data::OBS_END_ACQ, 200, dataLabel, fileName, detector);
            postEvent(data::OBS_START_READOUT, 1, dataLabel, fileName, detector);
            postEvent(data::OBS_END_READOUT, 1, dataLabel, fileName, detector);
            postEvent(data::OBS_START_DSET_WRITE, 200, dataLabel, fileName, detector);
            string error = copyDataFile(dataLocation, run.detector->sampleFile, fileName);
            if (!error.empty()) {
                return error;
            }
            postEvent(data::OBS_END_DSET_WRITE, 1, dataLabel, fileName, detector);
        }
    } catch (std::exception &e) {
        return run.detector->name + ": " + e.what();
    }
    return "";
}

// Throws if a value of the last APPLY is missing or not a number
static vector<Run> appliedRuns() {
    vector<Run> runs;
    for (const Detector &detector : DETECTORS) {
        string prefix = "SCO:DC:" + detector.settings;
        if (appliedValue(prefix + ".enabled") != "true") {
            continue;
        }
        Run run = {&detector, stol(appliedValue(prefix + ".intTime")),
                   stoi(appliedValue(prefix + ".integrationCount"))};
        runs.push_back(run);
    }
    return runs;
}

// Returns an empty string on success, otherwise the error message
static string integrateAll(const string &dataLabel) {
    vector<Run> runs = appliedRuns();
    if (runs.empty()) {
        return "No detector is enabled. Send an APPLY first";
    }
    string dataLocation = ServicesUtil::getProperty("DHS_SCIENCE_DATA_PATH", 1000);
    if (dataLocation.empty()) {
        return "GMP did not return DHS_SCIENCE_DATA_PATH";
    }

    atomic<int> fileNumber(0);
    vector<string> errors(runs.size());
    vector<thread> workers;
    for (size_t i = 0; i < runs.size(); i++) {
        cout << runs[i].detector->name << ": " << runs[i].count << " x " << runs[i].intTimeMs << " ms" << endl;
        workers.emplace_back([&, i]() { errors[i] = integrate(runs[i], dataLocation, dataLabel, fileNumber); });
    }
    for (thread &t : workers) {
        t.join();
    }
    for (const string &error : errors) {
        if (!error.empty()) {
            return error;
        }
    }
    return "";
}

static void observe(ActionId id, const string &dataLabel) {
    pHandlerResponse response;
    try {
        cout << "Observing " << dataLabel << endl;
        string error = integrateAll(dataLabel);
        if (error.empty()) {
            response = HandlerResponse::create(HandlerResponse::COMPLETED);
        } else {
            cerr << error << endl;
            response = HandlerResponse::createError(error);
        }
    } catch (std::exception &e) {
        // Includes GIAPI timeouts and APPLY values that are not numbers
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
            lock_guard<mutex> lock(appliedMutex);
            for (const string &key : config->getKeys()) {
                cout << "  " << key << " = " << config->getValue(key) << endl;
                applied[key] = config->getValue(key);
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
        for (const Detector &detector : DETECTORS) {
            StatusUtil::createStatusItem(fileNameStatus(detector), type::STRING);
        }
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
