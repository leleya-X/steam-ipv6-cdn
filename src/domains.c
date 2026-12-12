#include "config.h"

/* 取自原版 exe 的字符串池（steam_download2v6.go） */
const char *const g_domains[] = {
    "cdn-ali.content.steamchina.com",
    "cdn-ws.content.steamchina.com",
    "cdn-qc.content.steamchina.com",
    "steampipe.steamcontent.tnkjmec.com",
    "dl.steam.clngaa.com",
    "dl.steam.clngaa.com.z.ngaagslb.net",
    "files.steam.nsclouds.cn",
    "st.dl.eccdnx.com",
    "st.dl.bscstorage.net",
    "zmxzw.bscgslb.com",
    "static-gslb-cm.sycontroller.com",
    "gstore.val.manlaxy.com",
    "gstore.val.manlaxy.com.ctot.baishangeek.cn",
    "f86a8fa9-rh.wanwang.space",
    "f86a8fa9-rh.wanwang.space.ctot.baishangeek.cn",
    "st-dl-eccdnx.tliveapp.com",
    "st-dl-eccdnx.tliveapp.com.cdn.dnsv1.com",
    "xz.pphimalayanrt.com",
    "xz.pphimalayanrt.com.m.alikunlun.com",
    "2cdn.mileweb.cs.steampowered.com",
    "2cdn.mileweb.cs.steampowered.com.8686c.com",
    "lv.queniujq.cn",
    "ztgdl.v.smogfly.cn",
};

const int g_n_domains = (int)(sizeof(g_domains) / sizeof(g_domains[0]));
