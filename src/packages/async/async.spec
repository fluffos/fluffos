/* With the trailing callback: classic form, delivery via the callback,
   returns 0. With the callback OMITTED: returns a PROMISE (issue #1319)
   fulfilled with the value the callback would have received, or rejected
   with the failure value the callback would have received (async_read's
   negative int). `string s = await async_read(path);` */
mixed async_read(string, void | function);
mixed async_write(string, string, int, void | function);
mixed async_getdir(string, void | function);
/* get_dir()'s file specification and flag:
   `mixed *files = await async_get_dir("/dir/", -1);` */
/* The next three take their sync efun's arguments (plus the optional
   trailing callback) and deliver what async_read(), async_write() and
   async_getdir() deliver.
   read_file()'s optional start line and line count: */
mixed async_read_file(string, void | int | function, void | int | function, void | function);
/* write_file()'s optional flag: */
mixed async_write_file(string, string, void | int | function, void | function);
mixed async_get_dir(string, void | int | function, void | function);
#ifdef PACKAGE_DB
/* Same split as async_read(): callback present -> classic form, returns 0;
   callback omitted -> PROMISE fulfilled with the row count (the callback's
   argument on success) or rejected with the error string db_exec() would
   return. `int rows = await async_db_exec(handle, sql);` */
mixed async_db_exec(int, string, void | string | function, ...);
#endif
