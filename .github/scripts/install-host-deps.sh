#!/bin/bash

mirrors=(
	https://azure.archive.ubuntu.com/ubuntu/
	https://archive.ubuntu.com/ubuntu/
	https://mirrors.edge.kernel.org/ubuntu/
)

function install_deps() {
	for i in {1..5}; do
		sudo apt-get -q update &&
			sudo apt-get -qy install build-essential liburcu-dev &&
			return 0
		sleep 10
	done

	return 1
}

for mirror in "${mirrors[@]}"; do
	echo "Using mirror $mirror"
	sudo sed -i "/^URIs:/ { /security/! s|^URIs:.*|URIs: $mirror| }" \
	     /etc/apt/sources.list.d/ubuntu.sources
	install_deps && exit 0
done

echo "::error::Failed to install dependencies from all mirrors"
exit 1
