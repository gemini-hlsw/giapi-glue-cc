/**
 * Simulates a single SCORPIO observation end to end: opens it in GDS, stores
 * keywords, drops a sample FITS file in the DHS science data path, posts the
 * observation events through GIAPI and closes the observation in GDS.
 *
 * Requires GMP and GDS (port 8088) running on gmp.hostname.
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <list>
#include <signal.h>
#include <sstream>
#include <string>
#include <sys/time.h>
#include <time.h>
#include <vector>

#include <decaf/util/concurrent/TimeUnit.h>

#include <giapi/DataUtil.h>
#include <giapi/GiapiUtil.h>
#include <giapi/ServicesUtil.h>
#include <giapi/giapiexcept.h>
#include <src/util/PropertiesUtil.h>

#include <curlpp/Easy.hpp>
#include <curlpp/Exception.hpp>
#include <curlpp/Options.hpp>
#include <curlpp/cURLpp.hpp>

using namespace giapi;
using namespace std;

static const char *SAMPLE_FILE = "S20110427-01.fits";

static const char *openObservation = "{ \
    \"data_label\": \"%s\", \
    \"keywords\": [] \
  }";

static const char *closeObservation = "{ \
    \"data_label\": \"%s\" \
  }";

static const char *storeKeyword = "{\
    \"data_label\": \"%s\", \
    \"keywords\": [ \
      {\
        \"keyword\": \"GEMPRGID\", \
        \"value_type\": \"STRING\", \
        \"value\": \"1\" \
      },\
      {\
        \"keyword\": \"AMEND\", \
        \"value_type\": \"DOUBLE\", \
        \"value\": \"1000.0\" \
      } \
    ] \
  }";

static string formatRequest(const char *json, const string &dataLabel) {
    vector<char> buf(strlen(json) + dataLabel.size() + 1);
    snprintf(buf.data(), buf.size(), json, dataLabel.c_str());
    return string(buf.data());
}

static void copyDataFile(const string &dataLocation, const string &dataLabel) {
    string newLocation = dataLocation + "/" + dataLabel;

    ifstream in(SAMPLE_FILE, ifstream::binary);
    if (!in) {
        cerr << "Cannot read sample file " << SAMPLE_FILE << endl;
        exit(1);
    }
    ofstream out(newLocation.c_str(), ofstream::binary);
    if (!out) {
        // In Docker the DHS path is on the host and must be mounted at the same path
        cerr << "Cannot write " << newLocation
             << ". Does the DHS science data path exist here?" << endl;
        exit(1);
    }
    out << in.rdbuf();
    cout << "Copied " << SAMPLE_FILE << " to " << newLocation << endl;
}

static void postGDSRequest(const string &dataLabel, const string &route, const char *json) {
    try {
        curlpp::Cleanup cleaner;
        curlpp::Easy request;

        string body = formatRequest(json, dataLabel);
        istringstream instream(body);

        list<string> header;
        header.push_back("Content-Type: application/json");
        header.push_back("Content-Length: " + to_string(body.size()));

        using namespace curlpp::Options;
        string hostname = giapi::util::PropertiesUtil::Instance().getProperty("gmp.hostname");

        request.setOpt(new Url("http://" + hostname + ":8088/gds-seqexec/" + route));
        request.setOpt(new HttpHeader(header));
        request.setOpt(new Post(true));
        request.setOpt(new InfileSize(body.size()));
        request.setOpt(new ReadStream(&instream));

        request.perform();
    } catch (curlpp::LogicError &e) {
        cerr << "GDS " << route << " failed: " << e.what() << endl;
        exit(1);
    } catch (curlpp::RuntimeError &e) {
        cerr << "GDS " << route << " failed: " << e.what() << ". Is GDS up?" << endl;
        exit(1);
    }
}

static void postEvent(data::ObservationEvent eventType, int delayMs, const string &dataLabel) {
    cout << "POST " << eventType << endl;
    if (DataUtil::postObservationEvent(eventType, dataLabel) == status::ERROR) {
        cerr << "ERROR posting " << eventType << endl;
    }
    decaf::util::concurrent::TimeUnit::MILLISECONDS.sleep(delayMs);
}

static void terminate(int signal) {
    cout << "Exiting... " << endl;
    exit(1);
}

int main(int argc, char **argv) {
    try {
        cout << "Starting SCORPIO Observation Simulator" << endl;

        signal(SIGABRT, terminate);
        signal(SIGTERM, terminate);
        signal(SIGINT, terminate);

        // SCORPIO is at Gemini South, hence the S prefix
        stringstream ss;
        ss << "S" << time(NULL) << ".fits";
        string dataLabel = ss.str();
        cout << "Simulating datalabel " << dataLabel << endl;

        struct timeval start, end;
        gettimeofday(&start, NULL);
        postGDSRequest(dataLabel, "open-observation", openObservation);
        postGDSRequest(dataLabel, "keywords", storeKeyword);
        gettimeofday(&end, NULL);
        double dif = (end.tv_sec - start.tv_sec) * 1000.0
                     + (end.tv_usec - start.tv_usec) / 1000.0;
        cout << endl << "time to post gds requests:" << dif << " [ms]" << endl;

        string dataLocation = ServicesUtil::getProperty("DHS_SCIENCE_DATA_PATH", 1000);
        if (dataLocation.empty()) {
            cerr << "GMP did not return DHS_SCIENCE_DATA_PATH" << endl;
            return 1;
        }
        copyDataFile(dataLocation, dataLabel);

        postEvent(data::OBS_PREP, 400, dataLabel);
        postEvent(data::OBS_START_ACQ, 3000, dataLabel);
        postEvent(data::OBS_END_ACQ, 200, dataLabel);
        postEvent(data::OBS_START_READOUT, 1, dataLabel);
        postEvent(data::OBS_END_READOUT, 1, dataLabel);
        postEvent(data::OBS_START_DSET_WRITE, 200, dataLabel);
        postEvent(data::OBS_END_DSET_WRITE, 1, dataLabel);
        postGDSRequest(dataLabel, "close-observation", closeObservation);
    } catch (GmpException &e) {
        cerr << e.getMessage() << ". Is the GMP up?" << endl;
        return 1;
    }
    return 0;
}
