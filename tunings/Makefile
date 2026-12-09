collect:
	python3 tunings.py

tunings.tar.gz:
	@if [ -f $@ ]; then \
		echo "using cached $@"; \
	else \
		python3 tunings.py && tar -czvf $@ master_volume master_volume_dsd tone_control; \
	fi

all: tunings.tar.gz

.DEFAULT_GOAL := all
