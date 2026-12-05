# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 21K of event 'cycles'
# Event count (approx.): 53655192327
#
# Overhead  Command          Shared Object        Symbol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         
# ........  ...............  ...................  ......................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................
#
     3.89%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSRETQ_unsafe_stack
     1.64%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::static_files::implementation::load(std::vector<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >, std::allocator<std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > > >)
     1.44%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack
     1.37%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64
     1.32%  pace_http_gatew  [kernel.kallsyms]    [k] rep_movs_alternative
     1.31%  pace_http_gatew  [kernel.kallsyms]    [k] syscall_return_via_sysret
     1.24%  pace_http_gatew  pace_http_gateway    [.] pace::http::router::route_request(pace::http::request&&) const
     1.17%  pace_http_gatew  libc.so.6            [.] malloc
     1.16%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::content_hash(std::basic_string_view<char, std::char_traits<char> >)
     1.04%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::process_connection(pace::http1::(anonymous namespace)::process_connection<pace::tcp::stream, pace::http::handler>(pace::tcp::stream&, pace::http::handler const&, pace::http1::server_options const&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >, pace::deadline, pace::http::drain_signal*)::_ZN4pace5http112_GLOBAL__N_118process_connectionINS_3tcp6streamENS_4http7handlerEEENS_4taskIvEERT_RKT0_RKNS0_14server_optionsENSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS_8deadlineEPNS5_12drain_signalE.Frame*) [clone .actor]
     1.03%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::encode_response(pace::http::response const&, bool, bool, bool, std::optional<unsigned long>, bool) [clone .isra.0]
     0.97%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::request(pace::http::request&&)
     0.96%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_sendmsg_locked
     0.95%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::static_files::implementation::serve(pace::gateway::static_files::implementation::serve(std::shared_ptr<pace::gateway::static_files::implementation>, pace::http::request)::_ZN4pace7gateway12static_files14implementation5serveESt10shared_ptrIS2_ENS_4http7requestE.Frame*) [clone .actor]
     0.90%  pace_http_gatew  [kernel.kallsyms]    [k] clear_highpages_kasan_tagged
     0.89%  pace_http_gatew  pace_http_gateway    [.] pace::http::detail::buffered_handler<pace::gateway::static_files>::call(pace::http::request) const
     0.79%  pace_http_gatew  pace_http_gateway    [.] pace::http1::header_scan::parse_fields(pace::http::header_map&, std::basic_string_view<char, std::char_traits<char> >, unsigned long)
     0.78%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::read_impl(pace::tcp::stream::read_impl<false>(std::span<std::byte, 18446744073709551615ul>, bool)::_ZN4pace3tcp6stream9read_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultImEEmE4typeEEESt4spanISt4byteLm18446744073709551615EEb.Frame*) [clone .actor]
     0.74%  pace_http_gatew  [kernel.kallsyms]    [k] __tcp_transmit_skb
     0.72%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::read_request_head(pace::http1::(anonymous namespace)::read_request_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::limits, bool&)::_ZN4pace5http112_GLOBAL__N_117read_request_headINS_3tcp6streamEEENS_4taskISt8optionalINS1_14parsed_requestEEEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS0_6limitsERb.Frame*) [clone .actor]
     0.71%  pace_http_gatew  libc.so.6            [.] cfree
     0.71%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::parse_framing(pace::http::header_map const&, std::basic_string_view<char, std::char_traits<char> >, bool, bool)
     0.64%  pace_http_gatew  pace_http_gateway    [.] pace::http::header_map::header_map(std::initializer_list<pace::http::header_field>)
     0.63%  pace_http_gatew  libc.so.6            [.] 0x000000000016e35d
     0.61%  pace_http_gatew  [kernel.kallsyms]    [k] __dev_queue_xmit
     0.60%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_noprof
     0.57%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock_irqsave
     0.55%  pace_http_gatew  [kernel.kallsyms]    [k] __raw_callee_save___pv_queued_spin_unlock
     0.55%  pace_http_gatew  pace_http_gateway    [.] pace::task<pace::http::response> std::__invoke_impl<pace::task<pace::http::response>, pace::gateway::static_files&, pace::http::request>(std::__invoke_other, pace::gateway::static_files&, pace::http::request&&) [clone .isra.0]
     0.52%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::on_cancel(pace::cancellation_token, pace::unique_function<void (std::error_code)>)
     0.52%  pace_http_gatew  [kernel.kallsyms]    [k] skb_defer_free_flush
     0.50%  pace_http_gatew  [kernel.kallsyms]    [k] skb_release_data
     0.50%  pace_http_gatew  pace_http_gateway    [.] pace::http::detail::routing_handler::call(pace::http::request) const
     0.50%  pace_http_gatew  [kernel.kallsyms]    [k] native_write_msr
     0.48%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rcv_established
     0.47%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_node_noprof
     0.46%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::write_impl(pace::tcp::stream::write_impl<false>(std::span<std::byte const, 18446744073709551615ul>)::_ZN4pace3tcp6stream10write_implILb0EEENS_4taskINSt11conditionalIXT_ENS_6resultIvEEvE4typeEEESt4spanIKSt4byteLm18446744073709551615EE.Frame*) [clone .actor]
     0.46%  pace_http_gatew  [kernel.kallsyms]    [k] filemap_read
     0.45%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::valid_token(std::basic_string_view<char, std::char_traits<char> >)
     0.44%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::~request()
     0.43%  pace_http_gatew  [kernel.kallsyms]    [k] __netif_receive_skb_core.constprop.0
     0.43%  pace_http_gatew  [ext4]               [k] ext4_file_open
     0.43%  pace_http_gatew  [kernel.kallsyms]    [k] select_task_rq_fair
     0.41%  pace_http_gatew  pace_http_gateway    [.] pace::http::detail::invoke_buffered(pace::http::detail::invoke_buffered(std::shared_ptr<pace::http::detail::handler_base const>, pace::task<pace::http::response> (*)(pace::http::detail::handler_base const&, pace::http::request&&), pace::http::request)::_ZN4pace4http6detail15invoke_bufferedESt10shared_ptrIKNS1_12handler_baseEEPFNS_4taskINS0_8responseEEERS4_ONS0_7requestEESA_.Frame*) [clone .actor]
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output2
     0.40%  pace_http_gatew  pace_http_gateway    [.] pace::http::header_map::push_back(pace::http::header_field)
     0.40%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::read_head(pace::http1::(anonymous namespace)::read_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::limits, bool*, bool*)::_ZN4pace5http112_GLOBAL__N_19read_headINS_3tcp6streamEEENS_4taskISt8optionalISt17basic_string_viewIcSt11char_traitsIcEEEEERT_RNSt7__cxx1112basic_stringIcS9_SaIcEEENS0_6limitsEPbSL_.Frame*) [clone .actor]
     0.38%  pace_http_gatew  pace_http_gateway    [.] pace::http::handler::operator()(pace::http::request) const
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] fdget
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] do_dentry_open
     0.36%  pace_http_gatew  [kernel.kallsyms]    [k] pvclock_clocksource_read_nowd
     0.35%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::response(pace::http::response&&)
     0.35%  pace_http_gatew  [kernel.kallsyms]    [k] __virt_addr_valid
     0.35%  pace_http_gatew  [kernel.kallsyms]    [k] aa_inet_msg_perm
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] x64_sys_call
     0.33%  pace_http_gatew  libc.so.6            [.] 0x000000000016c053
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_unlock
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] ep_poll_callback
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_token::error() const
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::~response()
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::arm(pace::io_context::io_awaiter&, std::__n4861::coroutine_handle<void>)
     0.32%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::parse_field(std::basic_string_view<char, std::char_traits<char> >)
     0.31%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::insert(unsigned long, char const*)
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] try_to_wake_up
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] net_rx_action
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] __ip_queue_xmit
     0.29%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::write_response(pace::http1::(anonymous namespace)::write_response<pace::tcp::stream>(pace::tcp::stream&, pace::http::response&, bool&, bool, bool, pace::http1::server_options const&)::_ZN4pace5http112_GLOBAL__N_114write_responseINS_3tcp6streamEEENS_4taskIbEERT_RNS_4http8responseERbbbRKNS0_14server_optionsE.Frame*) [clone .actor]
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] try_charge_memcg
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] do_syscall_64
     0.29%  pace_http_gatew  pace_http_gateway    [.] pace::http::multiplex_fields::valid_authority(std::basic_string_view<char, std::char_traits<char> >)
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] dev_hard_start_xmit
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_lock
     0.28%  pace_http_gatew  pace_http_gateway    [.] pace::http::header_map::get(std::basic_string_view<char, std::char_traits<char> >) const
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_post_alloc_hook
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_write_xmit
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] __wake_up_common
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_free
     0.27%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::operator=(pace::http::response&&) [clone .isra.0]
     0.27%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_registration::~cancellation_registration()
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] path_openat
     0.26%  pace_http_gatew  pace_http_gateway    [.] pace::task<pace::http::response>::awaiter::await_resume()
     0.26%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*, unsigned long)
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_v4_rcv
     0.25%  pace_http_gatew  pace_http_gateway    [.] pace::http1::(anonymous namespace)::validate_output_field(pace::http::header_field const&)
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] __inet_lookup_established
     0.25%  pace_http_gatew  pace_http_gateway    [.] pace::detail::promise_base::operator new(unsigned long)
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64_safe_stack
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] __legitimize_mnt
     0.25%  pace_http_gatew  pace_http_gateway    [.] pace::http::router::select(pace::http::request const&, std::basic_string_view<char, std::char_traits<char> >, std::span<pace::http::router::route const, 18446744073709551615ul>*) const
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack_update_rtt
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] path_init
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_sendto
     0.24%  pace_http_gatew  [vdso]               [.] __vdso_clock_gettime
     0.24%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*)
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] sock_def_readable
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] __list_del_entry_valid_or_report
     0.24%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::run_loop()
     0.24%  pace_http_gatew  libc.so.6            [.] pthread_mutex_lock
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] sk_filter_trim_cap
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] ip_skb_dst_mtu
     0.23%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_replace(unsigned long, unsigned long, char const*, unsigned long)
     0.23%  pace_http_gatew  pace_http_gateway    [.] std::_Optional_payload_base<pace::http1::(anonymous namespace)::parsed_request>::_M_reset() [clone .part.0]
     0.22%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::stopped() const
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] __skb_datagram_iter
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] ip_output
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] __memcg_slab_free_hook
     0.21%  pace_http_gatew  [vdso]               [.] 0x000000000000092e
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] prandom_u32_state
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] __srcu_read_lock
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_data_queue
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] lock_sock_nested
     0.21%  pace_http_gatew  [kernel.kallsyms]    [k] atime_needs_update
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] netif_skb_features
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] tomoyo_init_request_info
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] __check_object_size
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_current_mss
     0.20%  pace_http_gatew  libc.so.6            [.] 0x000000000008f3a7
     0.20%  pace_http_gatew  [ext4]               [k] ext4_release_file
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_wfree
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] skb_attempt_defer_free
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] __account_obj_stock
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] __mod_timer
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_recvfrom
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] choose_idle_cpu
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] inet_recvmsg
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_recvmsg_locked
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] cp_new_stat
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] vfs_read
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_acked
     0.19%  pace_http_gatew  libc.so.6            [.] 0x000000000016aae4
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] handle_softirqs
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] process_backlog
     0.19%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::cancellation_handle::cancel()
     0.19%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::response()
     0.19%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.19%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::basic_string(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&&)
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] kvm_clock_get_cycles
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] memset_orig
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __smp_call_single_queue
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] __fsnotify_parent
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] ttwu_queue_wakelist
     0.18%  pace_http_gatew  [ext4]               [k] ext4_file_read_iter
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] apparmor_file_alloc_security
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_schedule_loss_probe
     0.18%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::__detail::_List_node_base::_M_hook(std::__detail::_List_node_base*)
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] generic_fillattr
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] __sk_mem_raise_allocated
     0.18%  pace_http_gatew  pace_http_gateway    [.] pace::http::header_map::reserve(unsigned long)
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] _find_first_bit
     0.17%  pace_http_gatew  libc.so.6            [.] pthread_cond_destroy
     0.17%  pace_http_gatew  pace_http_gateway    [.] pace::detail::promise_base::operator delete(void*, unsigned long)
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] bpf_get_current_cgroup_id
     0.17%  pace_http_gatew  pace_http_gateway    [.] pace::task<std::optional<std::basic_string_view<char, std::char_traits<char> > > > pace::http1::(anonymous namespace)::read_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::limits, bool*, bool*)
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] validate_xmit_skb
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] mod_memcg_state
     0.17%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_V2::system_category()
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rearm_rto
     0.17%  pace_http_gatew  pace_http_gateway    [.] char const* std::__find_if<char const*, __gnu_cxx::__ops::_Iter_negate<pace::http1::header_scan::valid_value_scalar(std::basic_string_view<char, std::char_traits<char> >)::{lambda(unsigned char)#1}> >(char const*, char const*, __gnu_cxx::__ops::_Iter_negate<pace::http1::header_scan::valid_value_scalar(std::basic_string_view<char, std::char_traits<char> >)::{lambda(unsigned char)#1}>, std::random_access_iterator_tag) [clone .isra.0]
     0.16%  pace_http_gatew  libc.so.6            [.] clock_gettime
     0.16%  pace_http_gatew  pace_http_gateway    [.] void pace::http1::(anonymous namespace)::phase_deadline::start<pace::tcp::stream>(pace::tcp::stream&, std::optional<std::chrono::duration<long, std::ratio<1l, 1000l> > >, pace::cancellation_source*) [clone .isra.0]
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] link_path_walk
     0.16%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::insert(unsigned long, char const*) [clone .constprop.0]
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] security_current_getlsmprop_subj
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::task<bool> pace::http1::(anonymous namespace)::write_response<pace::tcp::stream>(pace::tcp::stream&, pace::http::response&, bool&, bool, bool, pace::http1::server_options const&)
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __local_bh_enable_ip
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] tomoyo_file_open
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] enqueue_to_backlog
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::task<std::optional<pace::http1::(anonymous namespace)::parsed_request> > pace::http1::(anonymous namespace)::read_request_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http1::limits, bool&, pace::deadline)
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] ip_protocol_deliver_rcu
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] fsnotify_open_perm_and_set_mode
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] do_getname
     0.16%  pace_http_gatew  libc.so.6            [.] 0x000000000016b500
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] rw_verify_area
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] mntput
     0.15%  pace_http_gatew  libc.so.6            [.] 0x000000000016bf80
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] loopback_xmit
     0.15%  pace_http_gatew  pace_http_gateway    [.] pace::gateway::static_files::operator()(pace::http::request) const
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] alloc_empty_file
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] ip_rcv_finish_core
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] __bpf_tramp_enter
     0.15%  pace_http_gatew  [kernel.kallsyms]    [k] folio_mark_accessed


#
# (Tip: See assembly instructions with percentage: perf annotate <symbol>)
#
