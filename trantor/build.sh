#!/usr/bin/env bash
function build_trantor() {
    current_dir="${PWD}"
    build_dir='./build'
    if [ -d $build_dir ]; then
        echo "Deleted folder: ${build_dir}"
        rm -rf $build_dir
    fi
    echo "Created building folder: ${build_dir}"
    mkdir $build_dir

    echo "Entering folder: ${build_dir}"
    cd $build_dir

    echo "Start building trantor ..."
    if [ $1 -eq 1 ]; then
        cmake .. -DBUILD_TESTING=on
    else
        cmake ..
    fi
    if [ "$?" != "0" ]; then
        exit -1
    fi

    make
    if [ "$?" != "0" ]; then
        exit -1
    fi

    echo "Installing ..."
    sudo make install
    cd $current_dir
    exit 0
}

if [ "$1" = "-t" ]; then
    build_trantor 1
else
    build_trantor 0
fi
