.PHONY: all test dist clean

all:
	@echo "ionomon is Python: run ./ionomon --help"

test:
	./ionomon --self-test

dist:
	rm -f ../ionomon-src.tar.gz
	tar -C .. --owner=0 --group=0 -czf ../ionomon-src.tar.gz \
	    --exclude='__pycache__' --exclude='*.pyc' --exclude='*.tar.gz' ionomon
	@ls -l ../ionomon-src.tar.gz

clean:
	rm -rf __pycache__
