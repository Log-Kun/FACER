#ifndef COLLECTOR
#define COLLECTOR
void collector_bilibili(struct mg_connection *c, int ev, void *ev_data);
void collector_zhihu(struct mg_connection *c, int ev, void *ev_data);
#endif