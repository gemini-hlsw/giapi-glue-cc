FROM giapi-glue-cpp20-ext:rocky9
COPY . /home/software/giapi-glue-cc
# set common env variables for building
ENV GIAPI_ROOT=/home/software/giapi-glue-cc
ENV BOOST_ROOT=/home/software/giapi-glue-cc/external/boost
WORKDIR /home/software/giapi-glue-cc
# build lib giapi-glue and register library dirs so programs run without LD_LIBRARY_PATH.
# libcurl and expat are left out on purpose: registering them globally shadows the
# system copies that dnf depends on (the bundled curl has no SSL), breaking dnf.
RUN make && make install && \
    for d in apr/lib apr-util/lib activemq-cpp/lib log4cxx/lib64 curlpp/lib; do \
        echo ${GIAPI_ROOT}/external/$d; \
    done > /etc/ld.so.conf.d/giapi.conf && \
    echo ${GIAPI_ROOT}/install/lib >> /etc/ld.so.conf.d/giapi.conf && \
    ldconfig

ENTRYPOINT ["/bin/sh", "-c", "while true; do sleep 1000; done"]
