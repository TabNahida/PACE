# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 3K of event 'cycles'
# Event count (approx.): 9019549703
#
# Overhead  Shared Object  Symbol  IPC  [IPC Coverage]
# ........  ...................  .............................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................  ....................
#
4.23%  [kernel.kallsyms]  [k] entry_SYSRETQ_unsafe_stack  -  -
2.42%  pace_release_h3  [.] _aesni_ctr32_ghash_6x  -  -
1.91%  [kernel.kallsyms]  [k] memset_orig  -  -
1.80%  [kernel.kallsyms]  [k] syscall_return_via_sysret  -  -
1.74%  pace_release_h3  [.] pace::quic::detail::connection_state::flush() [clone .part.0]  -  -
1.66%  pace_release_h3  [.] conn_write_pkt  -  -
1.55%  [kernel.kallsyms]  [k] entry_SYSCALL_64  -  -
1.38%  [kernel.kallsyms]  [k] __udp_enqueue_schedule_skb  -  -
1.33%  libstdc++.so.6.0.33  [.] std::_Rb_tree_increment(std::_Rb_tree_node_base*)  -  -
1.30%  libc.so.6  [.] malloc  -  -
1.17%  [kernel.kallsyms]  [k] skb_defer_free_flush  -  -
1.07%  libc.so.6  [.] cfree  -  -
0.99%  pace_release_h3  [.] pace::quic::detail::connection_state::get_stream(long, bool)  -  -
0.92%  [kernel.kallsyms]  [k] __raw_callee_save___pv_queued_spin_unlock  -  -
0.87%  [kernel.kallsyms]  [k] __sys_sendto  -  -
0.84%  libc.so.6  [.] 0x000000000016c053  -  -
0.82%  [kernel.kallsyms]  [k] skb_set_owner_w  -  -
0.79%  [kernel.kallsyms]  [k] __alloc_skb  -  -
0.77%  pace_release_h3  [.] (anonymous namespace)::respond((anonymous namespace)::respond(pace::http::request)::_ZN12_GLOBAL__N_17respondEN4pace4http7requestE.Frame*) [clone .actor]  -  -
0.76%  [kernel.kallsyms]  [k] __rcu_read_unlock  -  -
0.76%  [kernel.kallsyms]  [k] udp_sendmsg  -  -
0.74%  [kernel.kallsyms]  [k] net_rx_action  -  -
0.74%  pace_release_h3  [.] pace::quic::detail::connection_state::collect()  -  -
0.74%  pace_release_h3  [.] aesni_encrypt  -  -
0.74%  [kernel.kallsyms]  [k] _raw_spin_lock_irqsave  -  -
0.69%  pace_release_h3  [.] CRYPTO_gcm128_aad  -  -
0.69%  [kernel.kallsyms]  [k] ip_finish_output2  -  -
0.68%  pace_release_h3  [.] aesni_gcm_encrypt  -  -
0.66%  [kernel.kallsyms]  [k] rep_movs_alternative  -  -
0.64%  pace_release_h3  [.] _aesni_ctr32_6x  -  -
0.64%  [kernel.kallsyms]  [k] fib_table_lookup  -  -
0.64%  [kernel.kallsyms]  [k] __dev_queue_xmit  -  -
0.54%  [kernel.kallsyms]  [k] __kmalloc_node_track_caller_noprof  -  -
0.53%  [kernel.kallsyms]  [k] __ip_append_data  -  -
0.52%  pace_release_h3  [.] ngtcp2_rtb_recv_ack  -  -
0.51%  [kernel.kallsyms]  [k] kmalloc_size_roundup  -  -
0.51%  [kernel.kallsyms]  [k] aa_inet_msg_perm  -  -
0.51%  pace_release_h3  [.] ngtcp2_conn_write_vmsg  -  -
0.51%  pace_release_h3  [.] pace::http3::serve_connection(pace::http3::serve_connection(pace::quic::connection, std::function<pace::task<pace::http::response> (pace::http::request)>, pace::http3::limits)::_ZN4pace5http316serve_connectionENS_4quic10connectionESt8functionIFNS_4taskINS_4http8responseEEENS5_7requestEEENS0_6limitsE.Frame*) [clone .actor]  -  -
0.51%  pace_release_h3  [.] ngtcp2_map_find  -  -
0.48%  [kernel.kallsyms]  [k] ep_poll_callback  -  -
0.46%  pace_release_h3  [.] gcm_cipher_internal  -  -
0.46%  pace_release_h3  [.] EVP_EncryptUpdate  -  -
0.46%  pace_release_h3  [.] generic_aes_gcm_cipher_update  -  -
0.46%  pace_release_h3  [.] pace::http3::(anonymous namespace)::session::header(nghttp3_conn*, long, int, nghttp3_rcbuf*, nghttp3_rcbuf*, unsigned char, void*, void*)::{lambda(pace::http3::(anonymous namespace)::session&)#1}::operator()(pace::http3::(anonymous namespace)::session&) const  -  -
0.44%  [kernel.kallsyms]  [k] __ip_select_ident  -  -
0.43%  libstdc++.so.6.0.33  [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)  -  -
0.41%  [kernel.kallsyms]  [k] loopback_xmit  -  -
0.41%  [kernel.kallsyms]  [k] __ip_make_skb  -  -
0.41%  [kernel.kallsyms]  [k] fdget  -  -
0.41%  [vdso]  [.] 0x000000000000092e  -  -
0.41%  pace_release_h3  [.] gcm_ghash_avx  -  -
0.41%  pace_release_h3  [.] pace::quic::stream::is_unidirectional() const  -  -
0.41%  [kernel.kallsyms]  [k] __netif_receive_skb_core.constprop.0  -  -
0.39%  [kernel.kallsyms]  [k] __rcu_read_lock  -  -
0.38%  pace_release_h3  [.] ngtcp2_opl_pop  -  -
0.38%  [kernel.kallsyms]  [k] __udp4_lib_lookup  -  -
0.38%  [kernel.kallsyms]  [k] sock_wfree  -  -
0.36%  pace_release_h3  [.] nghttp3_qpack_decoder_read_request  -  -
0.36%  pace_release_h3  [.] ossl_cipher_generic_block_update  -  -
0.36%  [kernel.kallsyms]  [k] __ip_dev_find  -  -
0.36%  [kernel.kallsyms]  [k] entry_SYSCALL_64_safe_stack  -  -
0.36%  pace_release_h3  [.] ossl_gcm_get_ctx_params  -  -
0.33%  [kernel.kallsyms]  [k] udp_send_skb  -  -
0.33%  [kernel.kallsyms]  [k] do_syscall_64  -  -
0.33%  pace_release_h3  [.] pace::quic::detail::connection_state::transmit()  -  -
0.33%  [kernel.kallsyms]  [k] do_softirq.part.0  -  -
0.31%  pace_release_h3  [.] pace::http::header_field& std::vector<pace::http::header_field, std::allocator<pace::http::header_field> >::emplace_back<pace::http::header_field>(pace::http::header_field&&) [clone .isra.0]  -  -
0.31%  [kernel.kallsyms]  [k] __check_object_size  -  -
0.31%  [kernel.kallsyms]  [k] fib_compute_spec_dst  -  -
0.31%  pace_release_h3  [.] CRYPTO_gcm128_encrypt_ctr32  -  -
0.31%  [kernel.kallsyms]  [k] ip_rcv_core  -  -
0.30%  pace_release_h3  [.] pace::quic::detail::connection_state::callbacks()::{lambda(ngtcp2_conn*, long, unsigned long, unsigned long, void*, void*)#1}::_FUN(ngtcp2_conn*, long, unsigned long, unsigned long, void*, void*)  -  -
0.30%  pace_release_h3  [.] CRYPTO_gcm128_finish  -  -
0.28%  pace_release_h3  [.] ngtcp2_ksl_len  -  -
0.28%  pace_release_h3  [.] std::_Rb_tree_iterator<std::pair<long const, pace::http3::(anonymous namespace)::stream_state> > std::_Rb_tree<long, std::pair<long const, pace::http3::(anonymous namespace)::stream_state>, std::_Select1st<std::pair<long const, pace::http3::(anonymous namespace)::stream_state> >, std::less<long>, std::allocator<std::pair<long const, pace::http3::(anonymous namespace)::stream_state> > >::_M_emplace_hint_unique<std::piecewise_construct_t const&, std::tuple<long const&>, std::tuple<> >(std::_Rb_tree_const_iterator<std::pair<long const, pace::http3::(anonymous namespace)::stream_state> >, std::piecewise_construct_t const&, std::tuple<long const&>&&, std::tuple<>&&) [clone .constprop.0] [clone .isra.0]  -  -
0.28%  libc.so.6  [.] 0x000000000016b6be  -  -
0.28%  libc.so.6  [.] 0x000000000009eb09  -  -
0.28%  [kernel.kallsyms]  [k] ip_route_output_key_hash_rcu  -  -
0.28%  pace_release_h3  [.] aesni_ecb_encrypt  -  -
0.28%  [kernel.kallsyms]  [k] _raw_spin_lock_irq  -  -
0.28%  [kernel.kallsyms]  [k] __srcu_read_lock  -  -
0.28%  [kernel.kallsyms]  [k] __check_heap_object  -  -
0.28%  libc.so.6  [.] 0x000000000016b50d  -  -
0.28%  pace_release_h3  [.] nghttp3_http_on_header  -  -
0.26%  [kernel.kallsyms]  [k] __wake_up_common  -  -
0.26%  [kernel.kallsyms]  [k] handle_softirqs  -  -
0.26%  pace_release_h3  [.] ossl_param_find_pidx  -  -
0.26%  pace_release_h3  [.] ngtcp2_conn_writev_stream_versioned  -  -
0.25%  pace_release_h3  [.] aesni_ctr32_encrypt_blocks  -  -
0.25%  [kernel.kallsyms]  [k] _find_next_bit  -  -
0.25%  [kernel.kallsyms]  [k] _raw_spin_lock  -  -
0.25%  pace_release_h3  [.] pace::http3::(anonymous namespace)::session::flush()  -  -
0.25%  pace_release_h3  [.] ngtcp2_conn_set_loss_detection_timer  -  -
0.25%  pace_release_h3  [.] std::_Function_handler<pace::task<pace::http::response> (pace::http::request), pace::task<pace::http::response> (*)(pace::http::request)>::_M_invoke(std::_Any_data const&, pace::http::request&&)  -  -
0.23%  [kernel.kallsyms]  [k] kfree  -  -
0.23%  [kernel.kallsyms]  [k] current_check_access_socket  -  -
0.23%  pace_release_h3  [.] pace::http3::(anonymous namespace)::session::respond(long, pace::http::response)  -  -
0.23%  libc.so.6  [.] 0x000000000016b682  -  -
0.23%  [kernel.kallsyms]  [k] skb_release_data  -  -
0.23%  [kernel.kallsyms]  [k] process_backlog  -  -
0.23%  pace_release_h3  [.] pace::io_context::stopped() const  -  -
0.23%  [kernel.kallsyms]  [k] __local_bh_enable_ip  -  -
0.23%  [kernel.kallsyms]  [k] fib_lookup_good_nhc  -  -
0.23%  pace_release_h3  [.] char const* std::__find_if<char const*, __gnu_cxx::__ops::_Iter_negate<pace::http3::(anonymous namespace)::valid_value(std::basic_string_view<char, std::char_traits<char> >)::{lambda(unsigned char)#1}> >(char const*, char const*, __gnu_cxx::__ops::_Iter_negate<pace::http3::(anonymous namespace)::valid_value(std::basic_string_view<char, std::char_traits<char> >)::{lambda(unsigned char)#1}>, std::random_access_iterator_tag) [clone .isra.0]  -  -
0.23%  [kernel.kallsyms]  [k] ip_output  -  -
0.23%  pace_release_h3  [.] pace::quic::detail::engine::receive()  -  -
0.23%  [kernel.kallsyms]  [k] udp4_lib_lookup2  -  -
0.23%  pace_release_h3  [.] EVP_CIPHER_get_nid  -  -
0.21%  pace_release_h3  [.] nghttp3_qpack_huffman_decode  -  -
0.21%  pace_release_h3  [.] CRYPTO_gcm128_encrypt  -  -
0.20%  [kernel.kallsyms]  [k] ipv4_pktinfo_prepare  -  -
0.20%  pace_release_h3  [.] pace::detail::http_dispatch::invoke(pace::detail::http_dispatch::invoke(std::shared_ptr<pace::detail::http_dispatch>, long, pace::http::request)::_ZN4pace6detail13http_dispatch6invokeESt10shared_ptrIS1_ElNS_4http7requestE.Frame*) [clone .actor]  -  -
0.20%  pace_release_h3  [.] nghttp3_stream_writev  -  -
0.20%  libstdc++.so.6.0.33  [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)  -  -
0.20%  libc.so.6  [.] 0x000000000016b540  -  -
0.20%  [kernel.kallsyms]  [k] _copy_from_iter  -  -
0.20%  pace_release_h3  [.] nghttp3_map_find  -  -
0.20%  [kernel.kallsyms]  [k] ip_route_output_flow  -  -
0.20%  [vdso]  [.] __vdso_clock_gettime  -  -
0.20%  [kernel.kallsyms]  [k] udp_rcv  -  -
0.20%  pace_release_h3  [.] evp_cipher_init_internal  -  -
0.20%  [kernel.kallsyms]  [k] raw_local_deliver  -  -
0.20%  pace_release_h3  [.] pace::detail::http_dispatch::start(long, pace::http::request)  -  -
0.20%  pace_release_h3  [.] conn_prepare_key_update  -  -
0.20%  libc.so.6  [.] 0x000000000008f3a8  -  -
0.20%  pace_release_h3  [.] ossl_param_construct  -  -
0.20%  libc.so.6  [.] 0x000000000009eda5  -  -
0.20%  libc.so.6  [.] 0x00000000000a1b54  -  -
0.19%  [kernel.kallsyms]  [k] sock_alloc_send_pskb  -  -
0.19%  [kernel.kallsyms]  [k] mod_memcg_state  -  -
0.18%  pace_release_h3  [.] ngtcp2_put_uvarint  -  -
0.18%  pace_release_h3  [.] pace::http3::(anonymous namespace)::session::receive(pace::quic::connection&)  -  -
0.18%  [kernel.kallsyms]  [k] udp_queue_rcv_one_skb  -  -
0.18%  libc.so.6  [.] 0x000000000016b6b9  -  -
0.18%  pace_release_h3  [.] ngtcp2_rst_on_pkt_sent  -  -
0.18%  [kernel.kallsyms]  [k] __virt_addr_valid  -  -
0.18%  pace_release_h3  [.] nghttp3_stream_update_ack_offset  -  -
0.18%  [kernel.kallsyms]  [k] siphash_3u32  -  -
0.18%  [kernel.kallsyms]  [k] entry_SYSCALL_64_after_hwframe  -  -
0.18%  pace_release_h3  [.] memcpy@plt  -  -
0.18%  pace_release_h3  [.] ngtcp2_ppe_encode_hd  -  -
0.18%  pace_release_h3  [.] pace::http3::(anonymous namespace)::session::acknowledge()  -  -
0.18%  libc.so.6  [.] 0x000000000016b595  -  -
0.18%  [kernel.kallsyms]  [k] enqueue_to_backlog  -  -
0.18%  pace_release_h3  [.] pace::io_context::timer_handle::cancel()  -  -
0.18%  libc.so.6  [.] 0x000000000008f3a7  -  -
0.18%  pace_release_h3  [.] gcm_init  -  -
0.18%  [kernel.kallsyms]  [k] __napi_poll  -  -
0.18%  pace_release_h3  [.] nghttp3_downcase  -  -
0.18%  [kernel.kallsyms]  [k] fpregs_assert_state_consistent  -  -
0.18%  [kernel.kallsyms]  [k] ipv4_mtu  -  -
0.18%  pace_release_h3  [.] ngtcp2_acktr_create_ack_frame  -  -
0.17%  pace_release_h3  [.] pace::http3::(anonymous namespace)::session::begin_headers(nghttp3_conn*, long, void*, void*)  -  -
0.15%  pace_release_h3  [.] std::_Function_handler<void (), pace::quic::detail::connection_state::refresh()::{lambda()#1}>::_M_invoke(std::_Any_data const&)  -  -
0.15%  [kernel.kallsyms]  [k] tomoyo_init_request_info  -  -
0.15%  [kernel.kallsyms]  [k] alloc_skb_with_frags  -  -
0.15%  libc.so.6  [.] sendto  -  -
0.15%  [kernel.kallsyms]  [k] sock_def_readable  -  -
0.15%  [kernel.kallsyms]  [k] __srcu_read_unlock  -  -
0.15%  pace_release_h3  [.] pace::io_context::run()  -  -
0.15%  [kernel.kallsyms]  [k] _copy_from_user  -  -
0.15%  [kernel.kallsyms]  [k] __x64_sys_sendto  -  -
0.15%  [kernel.kallsyms]  [k] xfrm_lookup_with_ifid  -  -
0.15%  pace_release_h3  [.] std::_Rb_tree_increment(std::_Rb_tree_node_base*)@plt  -  -
0.15%  pace_release_h3  [.] pace::quic::stream::pending_write_bytes() const  -  -
0.15%  pace_release_h3  [.] ngtcp2_ppe_final  -  -
0.15%  pace_release_h3  [.] ngtcp2_ksl_int64_greater_search  -  -
0.15%  [kernel.kallsyms]  [k] prandom_u32_state  -  -
0.15%  libc.so.6  [.] 0x000000000016b500  -  -
0.15%  [kernel.kallsyms]  [k] try_charge_memcg  -  -
0.15%  [kernel.kallsyms]  [k] security_sk_classify_flow  -  -
0.15%  libc.so.6  [.] 0x000000000009ec26  -  -
0.15%  pace_release_h3  [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::basic_string<std::allocator<char> >(char const*, std::allocator<char> const&) [clone .constprop.0]  -  -
0.15%  pace_release_h3  [.] ossl_gcm_einit  -  -
0.13%  [kernel.kallsyms]  [k] __ip_finish_output  -  -
0.13%  pace_release_h3  [.] ngtcp2_vec_len  -  -
0.13%  [kernel.kallsyms]  [k] dev_hard_start_xmit  -  -
0.13%  pace_release_h3  [.] nghttp3_qpack_lookup_stable  -  -
0.13%  libstdc++.so.6.0.33  [.] operator delete(void*)  -  -
0.13%  libc.so.6  [.] 0x000000000016b6b4  -  -
0.13%  pace_release_h3  [.] ossl_gcm_stream_final  -  -
0.13%  [kernel.kallsyms]  [k] __xfrm_policy_check2.constprop.0  -  -
0.13%  [kernel.kallsyms]  [k] __x86_indirect_thunk_rax  -  -
0.13%  libc.so.6  [.] 0x00000000000a16a0  -  -
0.13%  pace_release_h3  [.] ngtcp2_rtb_entry_objalloc_new  -  -
0.13%  libc.so.6  [.] 0x000000000009eb23  -  -
0.13%  libc.so.6  [.] 0x000000000008f3ce  -  -
0.13%  [kernel.kallsyms]  [k] qdisc_pkt_len_segs_init  -  -
0.13%  [kernel.kallsyms]  [k] security_socket_sendmsg  -  -
0.13%  [kernel.kallsyms]  [k] validate_xmit_skb  -  -
0.13%  pace_release_h3  [.] pace::cancellation_token::error() const  -  -
0.13%  pace_release_h3  [.] nghttp3_conn_read_bidi  -  -
0.13%  libc.so.6  [.] 0x000000000016b6c3  -  -
0.13%  pace_release_h3  [.] nghttp3_stream_outq_add  -  -
0.13%  pace_release_h3  [.] pace::http::response::operator=(pace::http::response&&) [clone .isra.0]  -  -
0.13%  pace_release_h3  [.] EVP_EncryptFinal_ex  -  -
0.13%  pace_release_h3  [.] ngtcp2_rtb_add  -  -
0.13%  pace_release_h3  [.] OSSL_PARAM_construct_end  -  -
0.13%  pace_release_h3  [.] ngtcp2_pkt_encode_hd_short  -  -
0.13%  [kernel.kallsyms]  [k] __sk_mem_raise_allocated  -  -
0.13%  pace_release_h3  [.] CRYPTO_gcm128_setiv  -  -
0.13%  libc.so.6  [.] 0x000000000009ebfb  -  -
0.13%  pace_release_h3  [.] nghttp3_stream_fill_outq  -  -
0.13%  [kernel.kallsyms]  [k] native_write_msr  -  -
0.10%  [kernel.kallsyms]  [k] ip_protocol_deliver_rcu  -  -
0.10%  pace_release_h3  [.] nghttp3_conn_on_headers  -  -
0.10%  pace_release_h3  [.] nghttp3_opl_pop  -  -
0.10%  libc.so.6  [.] 0x000000000009ecb7  -  -
0.10%  pace_release_h3  [.] nghttp3_stream_new  -  -
0.10%  [kernel.kallsyms]  [k] nf_hook_slow  -  -
0.10%  [kernel.kallsyms]  [k] sk_filter_trim_cap  -  -
0.10%  libstdc++.so.6.0.33  [.] operator delete(void*)@plt  -  -
0.10%  libc.so.6  [.] 0x000000000016b576  -  -
0.10%  [kernel.kallsyms]  [k] apparmor_ip_postroute  -  -
0.10%  [kernel.kallsyms]  [k] kmem_cache_alloc_node_noprof  -  -
0.10%  pace_release_h3  [.] pace::quic::(anonymous namespace)::write(pace::quic::detail::stream_state&, std::basic_string_view<char, std::char_traits<char> >)  -  -
0.10%  pace_release_h3  [.] nghttp3_qpack_encoder_encode_nv  -  -
0.10%  [kernel.kallsyms]  [k] __css_rstat_updated  -  -
0.10%  [kernel.kallsyms]  [k] ip_finish_output  -  -
0.10%  pace_release_h3  [.] bool std::operator==<char, std::char_traits<char>, std::allocator<char> >(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > const&, char const*)  -  -
0.10%  pace_release_h3  [.] ngtcp2_conn_extend_max_stream_offset  -  -
0.10%  [kernel.kallsyms]  [k] kmalloc_reserve  -  -
0.10%  pace_release_h3  [.] nghttp3_qpack_encoder_write_field_section_prefix  -  -
0.10%  pace_release_h3  [.] conn_recv_pkt  -  -
0.10%  pace_release_h3  [.] pace::http3::(anonymous namespace)::session::provide(nghttp3_conn*, long, nghttp3_vec*, unsigned long, unsigned int*, void*, void*)  -  -
0.10%  pace_release_h3  [.] ngtcp2_vec_copy_at_most  -  -
0.10%  pace_release_h3  [.] pace::http::request::request(pace::http::request&&)  -  -
0.10%  pace_release_h3  [.] ngtcp2_pkt_encode_frame  -  -
0.10%  pace_release_h3  [.] ngtcp2_pkt_hd_init  -  -
0.10%  pace_release_h3  [.] ngtcp2_ksl_lower_bound_search  -  -
0.10%  pace_release_h3  [.] ngtcp2_pkt_stream_max_datalen  -  -
0.10%  [kernel.kallsyms]  [k] choose_idle_cpu  -  -
0.10%  [kernel.kallsyms]  [k] tomoyo_check_inet_address  -  -
0.10%  [kernel.kallsyms]  [k] ip_send_check  -  -
0.10%  pace_release_h3  [.] gcm_gmult_clmul  -  -
0.10%  pace_release_h3  [.] log_pkt_hd  -  -
0.10%  pace_release_h3  [.] pace::quic::(anonymous namespace)::read(pace::quic::detail::stream_state&, std::span<char, 18446744073709551615ul>)  -  -
0.10%  pace_release_h3  [.] pace::io_context::on_cancel(pace::cancellation_token, std::function<void (std::error_code)>)  -  -
0.10%  pace_release_h3  [.] std::_Function_handler<void (), pace::quic::detail::connection_state::schedule()::{lambda()#1}>::_M_invoke(std::_Any_data const&)  -  -
0.10%  pace_release_h3  [.] conn_on_pkt_sent  -  -
0.10%  pace_release_h3  [.] nghttp3_qpack_encoder_ack_header  -  -
0.10%  libc.so.6  [.] 0x000000000016e369  -  -
0.10%  libc.so.6  [.] 0x00000000000a01d0  -  -
0.10%  [kernel.kallsyms]  [k] dst_release  -  -
0.10%  pace_release_h3  [.] pace::io_context::spawn(pace::task<void>)  -  -
0.10%  [kernel.kallsyms]  [k] ip_setup_cork.constprop.0  -  -
0.10%  pace_release_h3  [.] qpack_lookup_token  -  -
0.10%  libc.so.6  [.] clock_gettime  -  -
0.10%  [kernel.kallsyms]  [k] backlog_lock_irq_save  -  -
0.09%  pace_release_h3  [.] rtb_on_pkt_acked  -  -
0.08%  pace_release_h3  [.] ossl_gcm_cipher_final  -  -
0.08%  pace_release_h3  [.] EVP_CipherInit_ex  -  -
0.08%  pace_release_h3  [.] ngtcp2_get_uvarintlen  -  -
0.08%  [kernel.kallsyms]  [k] _raw_spin_unlock_irq  -  -
0.08%  pace_release_h3  [.] nghttp3_stream_write_header_block  -  -
0.08%  pace_release_h3  [.] nghttp3_rcbuf_decref  -  -
0.08%  pace_release_h3  [.] ossl_gcm_aad_update  -  -
0.08%  [kernel.kallsyms]  [k] x64_sys_call  -  -
0.08%  libc.so.6  [.] 0x000000000016b695  -  -
0.08%  pace_release_h3  [.] nghttp3_ringbuf_init  -  -
0.08%  pace_release_h3  [.] ossl_gcm_set_ctx_params  -  -
0.08%  libc.so.6  [.] 0x00000000000a16a4  -  -
0.08%  pace_release_h3  [.] ngtcp2_strm_rx_offset  -  -
0.08%  pace_release_h3  [.] conn_writev_stream  -  -
0.08%  [kernel.kallsyms]  [k] __raw_callee_save___kvm_vcpu_is_preempted  -  -
0.08%  pace_release_h3  [.] ngtcp2_map_insert  -  -
0.08%  pace_release_h3  [.] set_string_internal  -  -
0.08%  libc.so.6  [.] 0x00000000000a1240  -  -
0.08%  pace_release_h3  [.] ngtcp2_conn_update_rtt  -  -
0.08%  [kernel.kallsyms]  [k] __smp_call_single_queue  -  -
0.08%  [kernel.kallsyms]  [k] tomoyo_socket_sendmsg_permission  -  -
0.08%  [kernel.kallsyms]  [k] tomoyo_domain  -  -
0.08%  [kernel.kallsyms]  [k] eth_type_trans  -  -
0.08%  [kernel.kallsyms]  [k] skb_clone_tx_timestamp  -  -
0.08%  pace_release_h3  [.] nghttp3_pq_remove  -  -
0.08%  [kernel.kallsyms]  [k] mutex_lock  -  -
0.08%  pace_release_h3  [.] ngtcp2_ksl_update_key  -  -
0.08%  libc.so.6  [.] 0x000000000016b69b  -  -
0.08%  [kernel.kallsyms]  [k] apparmor_socket_sock_rcv_skb  -  -
0.08%  [kernel.kallsyms]  [k] ip_local_deliver  -  -
0.08%  [kernel.kallsyms]  [k] apparmor_socket_sendmsg  -  -
0.08%  [kernel.kallsyms]  [k] __wake_up_sync_key  -  -
0.08%  pace_release_h3  [.] nghttp3_conn_read_stream2  -  -
0.08%  libstdc++.so.6.0.33  [.] operator new(unsigned long)  -  -
0.08%  pace_release_h3  [.] ngtcp2_ppe_padding_size  -  -
0.08%  pace_release_h3  [.] ngtcp2_ksl_insert  -  -
0.08%  [kernel.kallsyms]  [k] __list_add_valid_or_report  -  -
0.08%  pace_release_h3  [.] cycle_less  -  -
0.08%  [kernel.kallsyms]  [k] move_addr_to_kernel  -  -
0.08%  [kernel.kallsyms]  [k] ip_make_skb  -  -
0.08%  pace_release_h3  [.] CRYPTO_gcm128_decrypt_ctr32  -  -
0.08%  pace_release_h3  [.] nghttp3_put_uint16be  -  -
0.08%  libc.so.6  [.] 0x00000000000a02e0  -  -
0.08%  pace_release_h3  [.] nghttp3_ksl_range_compar  -  -
0.08%  pace_release_h3  [.] EVP_DecryptUpdate  -  -
0.08%  [kernel.kallsyms]  [k] skb_pull_rcsum  -  -
0.08%  libc.so.6  [.] 0x00000000000a18cc  -  -
0.08%  pace_release_h3  [.] ngtcp2_ksl_remove  -  -
0.08%  pace_release_h3  [.] ossl_gcm_stream_update  -  -
0.08%  pace_release_h3  [.] ngtcp2_ppe_encode_frame  -  -
0.08%  [vdso]  [.] 0x0000000000000952  -  -
0.08%  [kernel.kallsyms]  [k] udp4_hwcsum  -  -
0.08%  libstdc++.so.6.0.33  [.] operator delete(void*, unsigned long)  -  -
0.08%  pace_release_h3  [.] nghttp3_qpack_huffman_encode  -  -
0.08%  [kernel.kallsyms]  [k] __usecs_to_jiffies  -  -
0.08%  libc.so.6  [.] 0x000000000016b59b  -  -
0.08%  pace_release_h3  [.] pace::quic::detail::connection_state::schedule()  -  -
0.08%  pace_release_h3  [.] pace::quic::detail::connection_state::callbacks()::{lambda(ngtcp2_conn*, unsigned int, long, unsigned long, unsigned char const*, unsigned long, void*, void*)#1}::_FUN(ngtcp2_conn*, unsigned int, long, unsigned long, unsigned char const*, unsigned long, void*, void*)  -  -
0.08%  [kernel.kallsyms]  [k] udp_recvmsg  -  -
0.08%  pace_release_h3  [.] nghttp3_stream_write_data  -  -
0.08%  pace_release_h3  [.] ngtcp2_gaptr_push  -  -
0.08%  pace_release_h3  [.] pace::quic::detail::connection_state::refresh()  -  -
0.08%  pace_release_h3  [.] EVP_CIPHER_CTX_get_nid  -  -
0.08%  libc.so.6  [.] 0x00000000000a1460  -  -
0.08%  pace_release_h3  [.] operator new(unsigned long)@plt  -  -
0.08%  libc.so.6  [.] 0x000000000016b73f  -  -
0.08%  libc.so.6  [.] pthread_mutex_unlock  -  -
0.08%  [kernel.kallsyms]  [k] __netif_receive_skb_one_core  -  -
0.08%  pace_release_h3  [.] conn_handle_skip_pkt  -  -
0.07%  pace_release_h3  [.] ngtcp2_crypto_encrypt  -  -
0.07%  [kernel.kallsyms]  [k] do_epoll_ctl_file  -  -
0.05%  pace_release_h3  [.] std::_Function_handler<void (), pace::quic::detail::connection_state::refresh()::{lambda()#1}>::_M_manager(std::_Any_data&, std::_Any_data const&, std::_Manager_operation)  -  -
0.05%  pace_release_h3  [.] ngtcp2_addr_init  -  -
0.05%  pace_release_h3  [.] nghttp3_qpack_put_varint  -  -
0.05%  libc.so.6  [.] 0x000000000009eb0e  -  -
0.05%  [kernel.kallsyms]  [k] security_sock_rcv_skb  -  -
0.05%  [kernel.kallsyms]  [k] _find_first_bit  -  -
0.05%  pace_release_h3  [.] EVP_EncryptInit_ex  -  -
0.05%  libc.so.6  [.] 0x00000000000a030c  -  -
0.05%  pace_release_h3  [.] ngtcp2_strm_get_acked_offset  -  -
0.05%  pace_release_h3  [.] CRYPTO_gcm128_tag  -  -
0.05%  pace_release_h3  [.] ngtcp2_frame_chain_stream_datacnt_objalloc_new  -  -
0.05%  libc.so.6  [.] pthread_cond_destroy  -  -
0.05%  libc.so.6  [.] 0x000000000016b61a  -  -
0.05%  pace_release_h3  [.] ngtcp2_ksl_range_exclusive_search  -  -
0.05%  pace_release_h3  [.] nghttp3_stream_get_buffered_datalen  -  -
0.05%  pace_release_h3  [.] ngtcp2_conn_update_pkt_tx_time  -  -
0.05%  pace_release_h3  [.] nghttp3_ringbuf_reserve  -  -
0.05%  pace_release_h3  [.] pace::quic::stream::is_local() const  -  -
0.05%  [kernel.kallsyms]  [k] x2apic_send_IPI  -  -
0.05%  pace_release_h3  [.] ngtcp2_qlog_pkt_sent_start  -  -
0.05%  [kernel.kallsyms]  [k] import_ubuf  -  -
0.05%  pace_release_h3  [.] ngtcp2_ksl_remove_hint  -  -
0.05%  pace_release_h3  [.] nghttp3_qpack_put_varint_len  -  -
0.05%  pace_release_h3  [.] pace::io_context::call_at(std::chrono::time_point<std::chrono::_V2::steady_clock, std::chrono::duration<long, std::ratio<1l, 1000000000l> > >, std::function<void ()>)  -  -
0.05%  [kernel.kallsyms]  [k] __skb_recv_udp  -  -
0.05%  pace_release_h3  [.] ngtcp2_pkt_encode_ack_frame  -  -
0.05%  pace_release_h3  [.] pace::quic::connection::try_accept_stream()  -  -
0.05%  libstdc++.so.6.0.33  [.] free@plt  -  -
0.05%  pace_release_h3  [.] pace::quic::connection::wait_events(pace::quic::connection::wait_events()::_ZN4pace4quic10connection11wait_eventsEv.Frame*) [clone .actor]  -  -
0.05%  pace_release_h3  [.] ngtcp2_crypto_create_nonce  -  -
0.05%  pace_release_h3  [.] nghttp3_ksl_update_key  -  -
0.05%  [kernel.kallsyms]  [k] inet_lookup_reuseport  -  -
0.05%  pace_release_h3  [.] pace::http::response::~response()  -  -
0.05%  pace_release_h3  [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_assign(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > const&)  -  -
0.05%  [kernel.kallsyms]  [k] select_task_rq_fair  -  -
0.05%  [kernel.kallsyms]  [k] __sys_recvfrom  -  -
0.05%  pace_release_h3  [.] ngtcp2_conn_handle_expiry  -  -
0.05%  pace_release_h3  [.] conn_delete_stream  -  -
0.05%  libc.so.6  [.] 0x00000000000a1456  -  -
0.05%  pace_release_h3  [.] ngtcp2_path_eq  -  -
0.05%  pace_release_h3  [.] ngtcp2_pkt_encode_stream_frame  -  -
0.05%  pace_release_h3  [.] ngtcp2_conn_close_stream_if_shut_rdwr  -  -
0.05%  [kernel.kallsyms]  [k] udp_unicast_rcv_skb  -  -
0.05%  pace_release_h3  [.] pace::io_context::cancellation_handle::cancel()  -  -
0.05%  pace_release_h3  [.] nghttp3_qpack_encoder_encode  -  -
0.05%  pace_release_h3  [.] nghttp3_stream_write_qpack_decoder_stream  -  -
0.05%  [kernel.kallsyms]  [k] inet_addr_hash.isra.0  -  -
0.05%  pace_release_h3  [.] ksl_cid_less_search  -  -
0.05%  pace_release_h3  [.] nghttp3_qpack_stream_new  -  -
0.05%  libc.so.6  [.] 0x000000000016b5a0  -  -
0.05%  libc.so.6  [.] 0x00000000000a0284  -  -
0.05%  pace_release_h3  [.] cipher_hw_aesni_ecb  -  -
0.05%  pace_release_h3  [.] nghttp3_conn_writev_stream  -  -
0.05%  pace_release_h3  [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::basic_string(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&&)  -  -
0.05%  [kernel.kallsyms]  [k] __sk_mem_schedule  -  -
0.05%  [kernel.kallsyms]  [k] ep_autoremove_wake_function  -  -
0.05%  pace_release_h3  [.] EVP_CIPHER_CTX_get_params  -  -
0.05%  pace_release_h3  [.] qpack_read_varint  -  -
0.05%  libc.so.6  [.] 0x000000000016b71c  -  -
0.05%  pace_release_h3  [.] nghttp3_ringbuf_get  -  -
0.05%  libc.so.6  [.] 0x000000000016b6cb  -  -
0.05%  pace_release_h3  [.] ngtcp2_crypto_hp_mask  -  -
0.05%  pace_release_h3  [.] nghttp3_ringbuf_full  -  -
0.05%  pace_release_h3  [.] pace::quic::detail::engine::read_pump(pace::quic::detail::engine::read_pump(std::weak_ptr<pace::quic::detail::engine>)::_ZN4pace4quic6detail6engine9read_pumpESt8weak_ptrIS2_E.Frame*) [clone .actor]  -  -
0.05%  [kernel.kallsyms]  [k] inet_recvmsg  -  -
0.05%  libc.so.6  [.] 0x000000000009edac  -  -
0.05%  libc.so.6  [.] 0x00000000000a1bae  -  -
0.05%  libc.so.6  [.] 0x000000000016e35d  -  -
0.05%  pace_release_h3  [.] ngtcp2_put_pkt_num  -  -
0.05%  [kernel.kallsyms]  [k] udp_queue_rcv_skb  -  -
0.05%  pace_release_h3  [.] EVP_CIPHER_get_block_size  -  -
0.05%  libc.so.6  [.] 0x00000000000a1445  -  -
0.05%  libc.so.6  [.] 0x00000000000a1be8  -  -
0.05%  pace_release_h3  [.] std::_Function_handler<void (), pace::quic::detail::connection_state::schedule()::{lambda()#1}>::_M_manager(std::_Any_data&, std::_Any_data const&, std::_Manager_operation)  -  -
0.05%  pace_release_h3  [.] nghttp3_range_len  -  -
0.05%  pace_release_h3  [.] nghttp3_qpack_encoder_lookup_dtable  -  -
0.05%  libstdc++.so.6.0.33  [.] std::_Rb_tree_increment(std::_Rb_tree_node_base const*)  -  -
0.05%  pace_release_h3  [.] ngtcp2_ksl_end  -  -
0.05%  pace_release_h3  [.] pace::quic::detail::connection_state::check(bool)  -  -
0.05%  pace_release_h3  [.] pace::http3::(anonymous namespace)::add_headers(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> >&, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > const&, pace::http3::limits, bool) [clone .isra.0]  -  -
0.05%  [kernel.kallsyms]  [k] __do_softirq  -  -
0.05%  libc.so.6  [.] 0x000000000016bf80  -  -
0.05%  [kernel.kallsyms]  [k] _copy_to_iter  -  -
0.05%  [kernel.kallsyms]  [k] ip_rcv_finish_core  -  -
0.05%  pace_release_h3  [.] ngtcp2_conn_get_expiry  -  -
0.05%  libc.so.6  [.] epoll_ctl  -  -
0.05%  [kernel.kallsyms]  [k] skb_attempt_defer_free  -  -
0.05%  pace_release_h3  [.] nghttp3_qpack_stream_context_init  -  -
0.05%  pace_release_h3  [.] nghttp3_stream_is_blocked  -  -
0.05%  [kernel.kallsyms]  [k] hook_socket_sendmsg  -  -
0.05%  [kernel.kallsyms]  [k] __list_del_entry_valid_or_report  -  -
0.05%  pace_release_h3  [.] ksl_insert_node  -  -
0.05%  pace_release_h3  [.] OSSL_PARAM_set_octet_string  -  -
0.05%  [kernel.kallsyms]  [k] __pcs_replace_empty_main  -  -
0.05%  libc.so.6  [.] 0x000000000016b562  -  -
0.05%  libc.so.6  [.] 0x000000000016b5a7  -  -
0.05%  [kernel.kallsyms]  [k] mem_cgroup_sk_charge  -  -
0.05%  pace_release_h3  [.] nghttp3_rcbuf_new  -  -
0.05%  [kernel.kallsyms]  [k] ip_send_skb  -  -
0.05%  pace_release_h3  [.] nghttp3_pq_empty  -  -
0.03%  [kernel.kallsyms]  [k] datagram_poll_queue  -  -
0.03%  pace_release_h3  [.] nghttp3_stream_del  -  -
0.03%  libc.so.6  [.] 0x00000000000a160b  -  -
0.03%  pace_release_h3  [.] nghttp3_conn_add_write_offset  -  -
0.03%  pace_release_h3  [.] nghttp3_pq_push  -  -
0.03%  pace_release_h3  [.] ngtcp2_conn_write_pkt_versioned  -  -
0.03%  libc.so.6  [.] 0x00000000000a1233  -  -
0.03%  pace_release_h3  [.] std::_Sp_counted_base<(__gnu_cxx::_Lock_policy)2>::_M_weak_release()  -  -
0.03%  pace_release_h3  [.] nghttp3_buf_init  -  -
0.03%  libc.so.6  [.] 0x000000000009ed8d  -  -
0.03%  libc.so.6  [.] 0x00000000000a1331  -  -
0.03%  pace_release_h3  [.] nghttp3_map_size  -  -
0.03%  pace_release_h3  [.] nghttp3_ksl_len  -  -
0.03%  libc.so.6  [.] 0x00000000000a116c  -  -
0.03%  libc.so.6  [.] 0x000000000016dbc8  -  -
0.03%  pace_release_h3  [.] aesni_gcm_decrypt  -  -
0.03%  libc.so.6  [.] 0x00000000000a032d  -  -
0.03%  [kernel.kallsyms]  [k] validate_xmit_xfrm  -  -
0.03%  libc.so.6  [.] 0x00000000000a1629  -  -
0.03%  libc.so.6  [.] 0x00000000000a15fa  -  -
0.03%  pace_release_h3  [.] ksl_pkt_range_greater_search  -  -
0.03%  libc.so.6  [.] 0x000000000016b556  -  -
0.03%  pace_release_h3  [.] nghttp3_qpack_decoder_get_decoder_streamlen2  -  -
0.03%  libc.so.6  [.] 0x000000000016b571  -  -
0.03%  pace_release_h3  [.] ngtcp2_log_rx_pkt_hd  -  -
0.03%  pace_release_h3  [.] nghttp3_pq_init  -  -
0.03%  libc.so.6  [.] 0x00000000000a14ca  -  -
0.03%  libc.so.6  [.] 0x000000000009eaf8  -  -
0.03%  pace_release_h3  [.] ref_min_cnt_less  -  -
0.03%  [kernel.kallsyms]  [k] bpf_lsm_socket_sock_rcv_skb  -  -
0.03%  pace_release_h3  [.] ngtcp2_ppe_init  -  -
0.03%  [kernel.kallsyms]  [k] __ip_local_out  -  -
0.03%  libc.so.6  [.] 0x00000000000a18e8  -  -
0.03%  libc.so.6  [.] 0x00000000000a1890  -  -
0.03%  pace_release_h3  [.] nghttp3_qpack_context_dtable_get  -  -
0.03%  libstdc++.so.6.0.33  [.] std::_V2::system_category()  -  -
0.03%  pace_release_h3  [.] nghttp3_get_uvarint  -  -
0.03%  pace_release_h3  [.] nghttp3_gaptr_is_pushed  -  -
0.03%  libc.so.6  [.] 0x00000000000a1b67  -  -
0.03%  pace_release_h3  [.] rtb_detect_lost_pkt  -  -
0.03%  libc.so.6  [.] 0x00000000000a11ee  -  -
0.03%  libc.so.6  [.] 0x00000000000a135a  -  -
0.03%  libc.so.6  [.] 0x000000000016b6d5  -  -
0.03%  pace_release_h3  [.] ngtcp2_qlog_pkt_sent_end  -  -
0.03%  libc.so.6  [.] 0x000000000009eb30  -  -
0.03%  [kernel.kallsyms]  [k] __update_load_avg_se  -  -
0.03%  [kernel.kallsyms]  [k] skb_release_head_state  -  -
0.03%  libc.so.6  [.] 0x00000000000a1624  -  -
0.03%  pace_release_h3  [.] ngtcp2_strm_update_rx_offset  -  -
0.03%  pace_release_h3  [.] pace::http3::(anonymous namespace)::session::end_stream(nghttp3_conn*, long, void*, void*)  -  -
0.03%  pace_release_h3  [.] std::__shared_count<(__gnu_cxx::_Lock_policy)2>::__shared_count(std::__shared_count<(__gnu_cxx::_Lock_policy)2> const&)  -  -
0.03%  libstdc++.so.6.0.33  [.] clock_gettime@plt  -  -
0.03%  libc.so.6  [.] 0x000000000016b635  -  -
0.03%  [vdso]  [.] 0x000000000000097b  -  -
0.03%  libstdc++.so.6.0.33  [.] std::_Hash_bytes(void const*, unsigned long, unsigned long)  -  -
0.03%  libc.so.6  [.] 0x000000000016b57c  -  -
0.03%  pace_release_h3  [.] EVP_DecryptFinal_ex  -  -
0.03%  libc.so.6  [.] 0x00000000000a18c8  -  -
0.03%  [kernel.kallsyms]  [k] percpu_counter_add_batch  -  -
0.03%  libc.so.6  [.] 0x000000000016b5b1  -  -
0.03%  libc.so.6  [.] 0x000000000016b12f  -  -
0.03%  libc.so.6  [.] 0x000000000009ecfc  -  -
0.03%  libc.so.6  [.] 0x000000000016b62f  -  -
0.03%  libc.so.6  [.] 0x00000000000a16b0  -  -
0.03%  libc.so.6  [.] 0x00000000000a1689  -  -
0.03%  libc.so.6  [.] 0x00000000000a11d2  -  -
0.03%  pace_release_h3  [.] ngtcp2_crypto_decrypt_cb  -  -
0.03%  pace_release_h3  [.] ngtcp2_ksl_int64_greater  -  -
0.03%  libc.so.6  [.] 0x00000000000a0ff5  -  -
0.03%  pace_release_h3  [.] ngtcp2_map_remove  -  -
0.03%  libc.so.6  [.] 0x00000000000a1800  -  -
0.03%  libc.so.6  [.] 0x000000000009ed80  -  -
0.03%  pace_release_h3  [.] nghttp3_nva_copy  -  -
0.03%  libc.so.6  [.] 0x000000000016b527  -  -
0.03%  libc.so.6  [.] 0x00000000000a1b50  -  -
0.03%  libc.so.6  [.] 0x000000000009ee3b  -  -
0.03%  libc.so.6  [.] 0x000000000016b586  -  -
0.03%  pace_release_h3  [.] nghttp3_stream_uni  -  -
0.03%  libc.so.6  [.] 0x00000000000a01cc  -  -
0.03%  libc.so.6  [.] 0x00000000000a1341  -  -
0.03%  pace_release_h3  [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_dispose()  -  -
0.03%  pace_release_h3  [.] ngtcp2_cid_eq  -  -
0.03%  pace_release_h3  [.] ngtcp2_rst_update_app_limited  -  -
0.03%  pace_release_h3  [.] ngtcp2_frame_chain_list_objalloc_del  -  -
0.03%  libc.so.6  [.] 0x000000000016ae58  -  -
0.03%  libc.so.6  [.] 0x00000000000a1841  -  -
0.03%  pace_release_h3  [.] ossl_gcm_setiv  -  -
0.03%  libc.so.6  [.] 0x00000000000a16bd  -  -
0.03%  pace_release_h3  [.] nghttp3_read_varint  -  -
0.03%  pace_release_h3  [.] ngtcp2_ksl_begin  -  -
0.03%  pace_release_h3  [.] nghttp3_qpack_encoder_write_static_indexed_name  -  -
0.03%  libstdc++.so.6.0.33  [.] malloc@plt  -  -
0.03%  libc.so.6  [.] 0x00000000000a1253  -  -
0.03%  pace_release_h3  [.] pace::http3::(anonymous namespace)::check_combined_headers(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > const&, std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > const&, pace::http3::limits) [clone .isra.0]  -  -
0.03%  libc.so.6  [.] 0x00000000000a1214  -  -
0.03%  libc.so.6  [.] 0x000000000016b604  -  -
0.03%  pace_release_h3  [.] ngtcp2_put_uvarintlen  -  -
0.03%  pace_release_h3  [.] pace::io_context::arm(pace::io_context::io_awaiter&, std::__n4861::coroutine_handle<void>)  -  -
0.03%  [kernel.kallsyms]  [k] inet_send_prepare  -  -
0.03%  libc.so.6  [.] 0x00000000000a14d0  -  -
0.03%  libc.so.6  [.] 0x000000000009ec45  -  -
0.03%  libc.so.6  [.] 0x000000000016b545  -  -
0.03%  libc.so.6  [.] 0x00000000000a0304  -  -
0.03%  [kernel.kallsyms]  [k] __x64_sys_recvfrom  -  -
0.03%  libc.so.6  [.] 0x000000000009ecd3  -  -
0.03%  pace_release_h3  [.] ngtcp2_conn_close_stream  -  -
0.03%  pace_release_h3  [.] nghttp3_frame_write_hd_len  -  -
0.03%  pace_release_h3  [.] ngtcp2_crypto_hp_mask_cb  -  -
0.03%  [kernel.kallsyms]  [k] sched_clock_cpu  -  -
0.03%  pace_release_h3  [.] ngtcp2_conn_read_pkt_versioned  -  -
0.03%  pace_release_h3  [.] ngtcp2_ksl_lower_bound  -  -
0.03%  [kernel.kallsyms]  [k] __pcs_replace_full_main  -  -
0.03%  pace_release_h3  [.] ossl_prov_is_running  -  -
0.03%  libc.so.6  [.] 0x000000000016dbaf  -  -
0.03%  pace_release_h3  [.] nghttp3_conn_create_stream  -  -
0.03%  pace_release_h3  [.] ngtcp2_strm_streamfrq_empty  -  -
0.03%  pace_release_h3  [.] OSSL_PARAM_construct_octet_string  -  -
0.03%  pace_release_h3  [.] pace::quic::stream::~stream()  -  -
0.03%  pace_release_h3  [.] nghttp3_map_remove  -  -
0.03%  libc.so.6  [.] 0x000000000009ec62  -  -
0.03%  libc.so.6  [.] 0x000000000016b6b0  -  -
0.03%  pace_release_h3  [.] conn_verify_ecn  -  -
0.03%  pace_release_h3  [.] EVP_CIPHER_CTX_get_block_size  -  -
0.03%  [kernel.kallsyms]  [k] ip_local_deliver_finish  -  -
0.03%  libc.so.6  [.] 0x000000000016ae61  -  -
0.03%  pace_release_h3  [.] map_insert  -  -
0.03%  pace_release_h3  [.] ngtcp2_range_intersect  -  -
0.03%  [kernel.kallsyms]  [k] __calc_smp_shares  -  -
0.03%  pace_release_h3  [.] ossl_param_is_empty  -  -
0.03%  libc.so.6  [.] 0x000000000009ee54  -  -
0.03%  libc.so.6  [.] realloc  -  -
0.03%  pace_release_h3  [.] pace::http3::(anonymous namespace)::session::header(nghttp3_conn*, long, int, nghttp3_rcbuf*, nghttp3_rcbuf*, unsigned char, void*, void*)  -  -
0.03%  pace_release_h3  [.] pace::quic::stream::try_read(std::span<char, 18446744073709551615ul>)  -  -
0.03%  pace_release_h3  [.] ngtcp2_addr_eq  -  -
0.03%  [vdso]  [.] 0x0000000000000957  -  -
0.03%  pace_release_h3  [.] ngtcp2_ringbuf_push_front  -  -
0.03%  libc.so.6  [.] 0x000000000016b6da  -  -
0.03%  [kernel.kallsyms]  [k] napi_consume_skb  -  -
0.03%  [kernel.kallsyms]  [k] ip_skb_dst_mtu  -  -
0.03%  pace_release_h3  [.] nghttp3_mem_malloc  -  -
0.03%  libc.so.6  [.] 0x000000000016b580  -  -
0.03%  libc.so.6  [.] 0x00000000000a0ffd  -  -
0.03%  pace_release_h3  [.] nghttp3_qpack_decoder_brel2abs  -  -
0.03%  libc.so.6  [.] 0x000000000016b5ad  -  -
0.03%  pace_release_h3  [.] ngtcp2_strm_shutdown  -  -
0.03%  pace_release_h3  [.] void std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_construct<char*>(char*, char*, std::forward_iterator_tag) [clone .isra.0]  -  -
0.03%  pace_release_h3  [.] ngtcp2_strm_init  -  -
0.03%  libc.so.6  [.] 0x00000000000a0feb  -  -
0.03%  [kernel.kallsyms]  [k] is_vmalloc_addr  -  -
0.03%  pace_release_h3  [.] ngtcp2_pkt_decode_stream_frame  -  -
0.03%  libc.so.6  [.] 0x000000000016b735  -  -
0.03%  pace_release_h3  [.] ksl_merge_node  -  -
0.03%  libc.so.6  [.] 0x00000000000a10d8  -  -
0.03%  libc.so.6  [.] 0x00000000000a15f8  -  -
0.03%  pace_release_h3  [.] pace::quic::detail::connection_state::callbacks()::{lambda(ngtcp2_conn*, unsigned int, long, unsigned long, unsigned long, void*, void*)#1}::_FUN(ngtcp2_conn*, unsigned int, long, unsigned long, unsigned long, void*, void*)  -  -
0.03%  pace_release_h3  [.] pace::detail::promise_base::~promise_base()  -  -
0.03%  libc.so.6  [.] 0x00000000000a02e9  -  -
0.03%  pace_release_h3  [.] strlen@plt  -  -
0.03%  libc.so.6  [.] 0x00000000000a163f  -  -
0.03%  [kernel.kallsyms]  [k] __skb_try_recv_from_queue  -  -
0.03%  pace_release_h3  [.] pace::quic::stream::try_write(std::basic_string_view<char, std::char_traits<char> >)  -  -
0.03%  libc.so.6  [.] 0x000000000016b572  -  -
0.03%  pace_release_h3  [.] ngtcp2_frame_decoder_decode  -  -
0.03%  [kernel.kallsyms]  [k] ep_send_events  -  -
0.03%  [vdso]  [.] 0x0000000000000948  -  -
0.03%  libc.so.6  [.] 0x000000000016e365  -  -
0.03%  pace_release_h3  [.] pace::http3::(anonymous namespace)::forbidden(std::basic_string_view<char, std::char_traits<char> >)  -  -
0.03%  libc.so.6  [.] 0x00000000000a1271  -  -
0.03%  pace_release_h3  [.] pace::http::request::~request()  -  -
0.03%  libc.so.6  [.] 0x0000000000097460  -  -
0.03%  [kernel.kallsyms]  [k] perf_event_task_tick  -  -
0.03%  pace_release_h3  [.] ksl_split_blk  -  -
0.03%  libc.so.6  [.] 0x00000000000a18a0  -  -
0.03%  pace_release_h3  [.] nghttp3_get_uvarintlen  -  -
0.03%  [kernel.kallsyms]  [k] ip_generic_getfrag  -  -
0.03%  pace_release_h3  [.] (anonymous namespace)::respond(pace::http::request)  -  -
0.03%  pace_release_h3  [.] conn_stream_acked_data  -  -
0.03%  libc.so.6  [.] 0x000000000009edf6  -  -
0.03%  pace_release_h3  [.] std::vector<pace::http::header_field, std::allocator<pace::http::header_field> >::~vector()  -  -
0.03%  [kernel.kallsyms]  [k] bpf_lsm_sk_getsecid  -  -
0.03%  pace_release_h3  [.] nghttp3_typed_buf_init  -  -
0.03%  [kernel.kallsyms]  [k] native_apic_msr_eoi  -  -
0.03%  libc.so.6  [.] 0x000000000009ebd0  -  -
0.03%  pace_release_h3  [.] ngtcp2_pkt_decode_version_cid  -  -
0.03%  pace_release_h3  [.] ngtcp2_conn_lost_pkt_expiry  -  -
0.03%  libc.so.6  [.] 0x000000000016e361  -  -
0.03%  libc.so.6  [.] __errno_location  -  -
0.03%  [kernel.kallsyms]  [k] netif_rx_internal  -  -
0.03%  libc.so.6  [.] 0x00000000000a19f0  -  -
0.03%  pace_release_h3  [.] pace::io_context::yield_awaiter::await_resume()  -  -
0.03%  pace_release_h3  [.] conn_recv_stream  -  -
0.03%  pace_release_h3  [.] ngtcp2_pkt_decode_hd_short  -  -
0.03%  libc.so.6  [.] 0x00000000000a035d  -  -
0.03%  pace_release_h3  [.] ngtcp2_buf_cap  -  -
0.03%  [kernel.kallsyms]  [k] __pv_queued_spin_lock_slowpath  -  -
0.03%  pace_release_h3  [.] ngtcp2_log_tx_pkt_hd  -  -
0.03%  pace_release_h3  [.] ngtcp2_conn_internal_expiry  -  -
0.03%  [kernel.kallsyms]  [k] calc_global_load  -  -
0.03%  libstdc++.so.6.0.33  [.] std::_Rb_tree_decrement(std::_Rb_tree_node_base*)  -  -
0.03%  libc.so.6  [.] 0x000000000016c09a  -  -
0.03%  libc.so.6  [.] 0x000000000016b5fe  -  -
0.03%  pace_release_h3  [.] nghttp3_qpack_decoder_emit_indexed  -  -
0.03%  pace_release_h3  [.] ngtcp2_path_copy  -  -
0.03%  pace_release_h3  [.] pace::task<pace::http::response>::awaiter::await_resume()  -  -
0.03%  [vdso]  [.] 0x0000000000000934  -  -
0.03%  [kernel.kallsyms]  [k] security_socket_recvmsg  -  -
0.03%  pace_release_h3  [.] nghttp3_gaptr_push  -  -
0.03%  libc.so.6  [.] 0x00000000000a181b  -  -
0.03%  libc.so.6  [.] 0x00000000000a18ec  -  -
0.03%  libc.so.6  [.] 0x00000000000a1028  -  -
0.03%  pace_release_h3  [.] nghttp3_put_uvarint  -  -
0.03%  libc.so.6  [.] 0x000000000016b73a  -  -
0.03%  libc.so.6  [.] 0x00000000000a137f  -  -
0.03%  libc.so.6  [.] 0x000000000016b54f  -  -
0.03%  pace_release_h3  [.] std::function<void ()>& std::deque<std::function<void ()>, std::allocator<std::function<void ()> > >::emplace_back<std::function<void ()> >(std::function<void ()>&&) [clone .isra.0]  -  -
0.03%  libc.so.6  [.] 0x00000000000a12db  -  -
0.03%  [kernel.kallsyms]  [k] apparmor_socket_recvmsg  -  -
0.03%  pace_release_h3  [.] ngtcp2_conn_extend_max_offset  -  -
0.03%  pace_release_h3  [.] pace::quic::connection::wait_events()  -  -
0.03%  [kernel.kallsyms]  [k] netdev_core_pick_tx  -  -
0.03%  pace_release_h3  [.] nghttp3_conn_update_ack_offset  -  -
0.03%  pace_release_h3  [.] nghttp3_range_cut  -  -
0.03%  pace_release_h3  [.] ngtcp2_ksl_range_search  -  -
0.03%  [kernel.kallsyms]  [k] _raw_spin_unlock_irqrestore  -  -
0.03%  libc.so.6  [.] 0x000000000008f3cd  -  -
0.03%  pace_release_h3  [.] ngtcp2_rst_on_ack_recv  -  -
0.03%  libc.so.6  [.] 0x00000000000a134a  -  -
0.03%  pace_release_h3  [.] std::_Sp_counted_ptr_inplace<pace::quic::detail::stream_state, std::allocator<void>, (__gnu_cxx::_Lock_policy)2>::_M_destroy()  -  -
0.03%  [kernel.kallsyms]  [k] netif_skb_features  -  -
0.03%  pace_release_h3  [.] ngtcp2_acktr_add  -  -
0.03%  libc.so.6  [.] 0x00000000000a0fe9  -  -
0.03%  pace_release_h3  [.] ngtcp2_path_storage_zero  -  -
0.03%  libc.so.6  [.] 0x000000000008f35a  -  -
0.03%  libc.so.6  [.] 0x000000000008f3c8  -  -
0.03%  libc.so.6  [.] 0x00000000000a100b  -  -
0.03%  libc.so.6  [.] 0x000000000016b554  -  -
0.03%  [kernel.kallsyms]  [k] skb_free_head  -  -
0.03%  libc.so.6  [.] 0x00000000000a1043  -  -
0.03%  libc.so.6  [.] 0x000000000009ed95  -  -
0.03%  libc.so.6  [.] 0x00000000000a1944  -  -
0.03%  libc.so.6  [.] 0x000000000009ecc9  -  -
0.03%  pace_release_h3  [.] EVP_CIPHER_CTX_get_iv_length  -  -
0.03%  [kernel.kallsyms]  [k] llist_reverse_order  -  -
0.03%  pace_release_h3  [.] operator delete(void*, unsigned long)@plt  -  -
0.03%  pace_release_h3  [.] nghttp3_qpack_stream_context_reset  -  -
0.03%  pace_release_h3  [.] pace::http3::(anonymous namespace)::wire_headers(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> >&)  -  -
0.03%  pace_release_h3  [.] ngtcp2_cpymem  -  -
0.03%  libc.so.6  [.] 0x000000000016b590  -  -
0.03%  libc.so.6  [.] 0x000000000009eaf0  -  -
0.03%  pace_release_h3  [.] ossl_gcm_dinit  -  -
0.03%  pace_release_h3  [.] ngtcp2_rtb_lost_pkt_ts  -  -
0.03%  pace_release_h3  [.] ngtcp2_acktr_recv_ack  -  -
0.03%  [kernel.kallsyms]  [k] try_to_wake_up  -  -
0.03%  libc.so.6  [.] 0x00000000000a0280  -  -
0.03%  pace_release_h3  [.] nghttp3_stream_require_schedule  -  -
0.03%  [kernel.kallsyms]  [k] timekeeping_update_from_shadow.constprop.0  -  -
0.03%  libc.so.6  [.] 0x00000000000a167c  -  -
0.03%  libc.so.6  [.] 0x000000000016b610  -  -
0.03%  libc.so.6  [.] 0x000000000016b629  -  -
0.03%  libc.so.6  [.] 0x00000000000a03b1  -  -
0.03%  pace_release_h3  [.] pace::io_context::completed(void*, std::__n4861::coroutine_handle<void>)  -  -
0.02%  libc.so.6  [.] 0x00000000000a1664  -  -
0.02%  pace_release_h3  [.] std::_Rb_tree_iterator<std::pair<long const, pace::http3::(anonymous namespace)::transport_state> > std::_Rb_tree<long, std::pair<long const, pace::http3::(anonymous namespace)::transport_state>, std::_Select1st<std::pair<long const, pace::http3::(anonymous namespace)::transport_state> >, std::less<long>, std::allocator<std::pair<long const, pace::http3::(anonymous namespace)::transport_state> > >::_M_emplace_hint_unique<std::piecewise_construct_t const&, std::tuple<long const&>, std::tuple<pace::quic::stream&&> >(std::_Rb_tree_const_iterator<std::pair<long const, pace::http3::(anonymous namespace)::transport_state> >, std::piecewise_construct_t const&, std::tuple<long const&>&&, std::tuple<pace::quic::stream&&>&&) [clone .constprop.0]  -  -
0.02%  libc.so.6  [.] 0x00000000000a1adf  -  -
0.02%  pace_release_h3  [.] ngtcp2_pq_empty  -  -
0.02%  libc.so.6  [.] 0x000000000016b079  -  -
0.02%  libc.so.6  [.] 0x000000000008f34d  -  -


#
# (Tip: If you have debuginfo enabled, try: perf report -s sym,srcline)
#
