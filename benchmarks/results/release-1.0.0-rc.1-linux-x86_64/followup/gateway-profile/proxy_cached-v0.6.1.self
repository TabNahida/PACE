# To display the perf.data header info, please use --header/--header-only options.
#
#
# Total Lost Samples: 0
#
# Samples: 9K of event 'cycles'
# Event count (approx.): 24388599210
#
# Overhead  Command          Shared Object        Symbol                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               
# ........  ...............  ...................  .....................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................................
#
     3.09%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSRETQ_unsafe_stack
     2.42%  pace_http_gatew  pace_http_gateway    [.] pace::http::detail::invoke_handler(pace::http::detail::invoke_handler<pace::http::reverse_proxy>(std::shared_ptr<pace::http::reverse_proxy>, pace::http::request)::_ZN4pace4http6detail14invoke_handlerINS0_13reverse_proxyEEENS_4taskINS0_8responseEEESt10shared_ptrIT_ENS0_7requestE.Frame*) [clone .actor]
     2.03%  pace_http_gatew  libc.so.6            [.] malloc
     1.82%  pace_http_gatew  libc.so.6            [.] cfree
     1.60%  pace_http_gatew  [kernel.kallsyms]    [k] rep_movs_alternative
     1.59%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::encode_response(pace::http::response const&, bool, bool, bool, std::optional<unsigned long>) [clone .isra.0]
     1.46%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_request_head(pace::http::(anonymous namespace)::read_request_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, bool&)::_ZN4pace4http12_GLOBAL__N_117read_request_headINS_3tcp6streamEEENS_4taskISt8optionalINS1_14parsed_requestEEEERT_RNSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEENS0_6limitsERb.Frame*) [clone .actor]
     1.45%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack
     1.44%  pace_http_gatew  [kernel.kallsyms]    [k] clear_highpages_kasan_tagged
     1.24%  pace_http_gatew  [kernel.kallsyms]    [k] __tcp_transmit_skb
     1.20%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_sendmsg_locked
     1.20%  pace_http_gatew  pace_http_gateway    [.] pace::http::reverse_proxy::operator()(pace::http::request) const
     1.20%  pace_http_gatew  [kernel.kallsyms]    [k] syscall_return_via_sysret
     1.19%  pace_http_gatew  pace_http_gateway    [.] pace::http::reverse_proxy::implementation::serve(pace::http::reverse_proxy::implementation::serve(std::shared_ptr<pace::http::reverse_proxy::implementation>, pace::http::request)::_ZN4pace4http13reverse_proxy14implementation5serveESt10shared_ptrIS2_ENS0_7requestE.Frame*) [clone .actor]
     1.09%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64
     1.08%  pace_http_gatew  [kernel.kallsyms]    [k] skb_defer_free_flush
     1.07%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::process_connection(pace::http::(anonymous namespace)::process_connection<pace::tcp::stream, std::function<pace::task<pace::http::response> (pace::http::request)> >(pace::tcp::stream&, std::function<pace::task<pace::http::response> (pace::http::request)> const&, pace::http::server_options const&)::_ZN4pace4http12_GLOBAL__N_118process_connectionINS_3tcp6streamESt8functionIFNS_4taskINS0_8responseEEENS0_7requestEEEEENS6_IvEERT_RKT0_RKNS0_14server_optionsE.Frame*) [clone .actor]
     1.06%  pace_http_gatew  [kernel.kallsyms]    [k] __pv_queued_spin_lock_slowpath
     1.02%  pace_http_gatew  [kernel.kallsyms]    [k] __raw_callee_save___pv_queued_spin_unlock
     0.95%  pace_http_gatew  [kernel.kallsyms]    [k] skb_release_data
     0.92%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::read_some(pace::tcp::stream::read_some(std::span<char, 18446744073709551615ul>)::_ZN4pace3tcp6stream9read_someESt4spanIcLm18446744073709551615EE.Frame*) [clone .actor]
     0.91%  pace_http_gatew  pace_http_gateway    [.] std::_Function_handler<pace::task<pace::http::response> (pace::http::request), pace::http::make_handler<pace::http::reverse_proxy>(pace::http::reverse_proxy&&)::{lambda(pace::http::request)#1}>::_M_invoke(std::_Any_data const&, pace::http::request&&)
     0.89%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::on_cancel(pace::cancellation_token, std::function<void (std::error_code)>)
     0.81%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_framing(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > const&, std::basic_string_view<char, std::char_traits<char> >, bool)
     0.80%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::valid_token(std::basic_string_view<char, std::char_traits<char> >)
     0.79%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock_irqsave
     0.78%  pace_http_gatew  [kernel.kallsyms]    [k] fdget
     0.77%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::read_head(pace::http::(anonymous namespace)::read_head<pace::tcp::stream>(pace::tcp::stream&, std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >&, pace::http::limits, bool*)::_ZN4pace4http12_GLOBAL__N_19read_headINS_3tcp6streamEEENS_4taskISt8optionalINSt7__cxx1112basic_stringIcSt11char_traitsIcESaIcEEEEEERT_RSC_NS0_6limitsEPb.Frame*) [clone .actor]
     0.73%  pace_http_gatew  pace_http_gateway    [.] pace::tcp::stream::write_all(pace::tcp::stream::write_all(std::basic_string_view<char, std::char_traits<char> >)::_ZN4pace3tcp6stream9write_allESt17basic_string_viewIcSt11char_traitsIcEE.Frame*) [clone .actor]
     0.71%  pace_http_gatew  [kernel.kallsyms]    [k] __inet_lookup_established
     0.71%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_alloc_node_noprof
     0.66%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output2
     0.66%  pace_http_gatew  libc.so.6            [.] 0x000000000016b6be
     0.64%  pace_http_gatew  [kernel.kallsyms]    [k] __netif_receive_skb_core.constprop.0
     0.63%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::arm(pace::io_context::io_awaiter&, std::__n4861::coroutine_handle<void>)
     0.61%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::~request()
     0.60%  pace_http_gatew  [kernel.kallsyms]    [k] pvclock_clocksource_read_nowd
     0.59%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_field(std::basic_string_view<char, std::char_traits<char> >)
     0.58%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_insert_and_rebalance(bool, std::_Rb_tree_node_base*, std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.58%  pace_http_gatew  pace_http_gateway    [.] std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>::_M_move_assign(std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>&&)
     0.55%  pace_http_gatew  pace_http_gateway    [.] pace::http::router::operator()(pace::http::request) const
     0.52%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::parse_fields(std::basic_string_view<char, std::char_traits<char> >, unsigned long)
     0.52%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::write_response(pace::http::(anonymous namespace)::write_response<pace::tcp::stream>(pace::tcp::stream&, std::variant<pace::http::response, pace::http::streaming_response>&, bool&, bool, bool, pace::http::server_options const&)::_ZN4pace4http12_GLOBAL__N_114write_responseINS_3tcp6streamEEENS_4taskIbEERT_RSt7variantIJNS0_8responseENS0_18streaming_responseEEERbbbRKNS0_14server_optionsE.Frame*) [clone .actor]
     0.52%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_token::error() const
     0.51%  pace_http_gatew  [kernel.kallsyms]    [k] __dev_queue_xmit
     0.48%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::cancellation_handle::cancel()
     0.48%  pace_http_gatew  [kernel.kallsyms]    [k] aa_inet_msg_perm
     0.48%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::find_local_state(void const*)
     0.48%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_ack_update_rtt
     0.47%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_recvmsg_locked
     0.47%  pace_http_gatew  [kernel.kallsyms]    [k] net_rx_action
     0.46%  pace_http_gatew  pace_http_gateway    [.] std::enable_if<((__exactly_once<std::_Nth_type<__accepted_index<pace::http::response&&>, pace::http::response, pace::http::streaming_response>::type>)&&(is_constructible_v<std::_Nth_type<__accepted_index<pace::http::response&&>, pace::http::response, pace::http::streaming_response>::type, pace::http::response>))&&(is_assignable_v<std::_Nth_type<__accepted_index<pace::http::response&&>, pace::http::response, pace::http::streaming_response>::type&, pace::http::response>), std::variant<pace::http::response, pace::http::streaming_response>&>::type std::variant<pace::http::response, pace::http::streaming_response>::operator=<pace::http::response>(pace::http::response&&) [clone .isra.0]
     0.46%  pace_http_gatew  [kernel.kallsyms]    [k] ip_rcv_finish_core
     0.46%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_v4_rcv
     0.45%  pace_http_gatew  [kernel.kallsyms]    [k] mod_memcg_state
     0.43%  pace_http_gatew  [kernel.kallsyms]    [k] _raw_spin_lock
     0.43%  pace_http_gatew  [kernel.kallsyms]    [k] sock_def_readable
     0.42%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_event_new_data_sent
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] native_write_msr
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_sendto
     0.41%  pace_http_gatew  [kernel.kallsyms]    [k] ep_item_poll.isra.0
     0.41%  pace_http_gatew  libc.so.6            [.] 0x000000000016b6b4
     0.40%  pace_http_gatew  pace_http_gateway    [.] std::_Function_handler<pace::task<pace::http::response> (pace::http::request), pace::http::router>::_M_invoke(std::_Any_data const&, pace::http::request&&)
     0.40%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_write_xmit
     0.40%  pace_http_gatew  [kernel.kallsyms]    [k] __virt_addr_valid
     0.40%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::_M_replace(unsigned long, unsigned long, char const*, unsigned long)
     0.39%  pace_http_gatew  [kernel.kallsyms]    [k] ep_poll_callback
     0.39%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::trailer_declaration(std::vector<pace::http::header_field, std::allocator<pace::http::header_field> > const&)
     0.38%  pace_http_gatew  [kernel.kallsyms]    [k] select_task_rq_fair
     0.38%  pace_http_gatew  [kernel.kallsyms]    [k] __wake_up_common
     0.38%  pace_http_gatew  pace_http_gateway    [.] pace::http::request::request(pace::http::request&&)
     0.38%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::response(pace::http::response const&)
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] handle_softirqs
     0.37%  pace_http_gatew  pace_http_gateway    [.] pace::detail::cancellation_registration::~cancellation_registration()
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_cong_avoid
     0.37%  pace_http_gatew  [kernel.kallsyms]    [k] skb_attempt_defer_free
     0.37%  pace_http_gatew  pace_http_gateway    [.] pace::task<pace::http::response>::awaiter::await_resume()
     0.35%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::_Rb_tree_rebalance_for_erase(std::_Rb_tree_node_base*, std::_Rb_tree_node_base&)
     0.35%  pace_http_gatew  [kernel.kallsyms]    [k] do_syscall_64
     0.35%  pace_http_gatew  pace_http_gateway    [.] char const* std::__find_if<char const*, __gnu_cxx::__ops::_Iter_negate<pace::http::(anonymous namespace)::valid_value(std::basic_string_view<char, std::char_traits<char> >)::{lambda(unsigned char)#1}> >(char const*, char const*, __gnu_cxx::__ops::_Iter_negate<pace::http::(anonymous namespace)::valid_value(std::basic_string_view<char, std::char_traits<char> >)::{lambda(unsigned char)#1}>, std::random_access_iterator_tag) [clone .isra.0]
     0.35%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*)
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] do_softirq.part.0
     0.34%  pace_http_gatew  pace_http_gateway    [.] std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> >::append(char const*, unsigned long)
     0.34%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rcv_established
     0.33%  pace_http_gatew  pace_http_gateway    [.] pace::task<std::optional<pace::http::(anonymous namespace)::parsed_request> >::awaiter::await_resume()
     0.33%  pace_http_gatew  [kernel.kallsyms]    [k] try_charge_memcg
     0.32%  pace_http_gatew  libc.so.6            [.] pthread_mutex_lock
     0.32%  pace_http_gatew  [kernel.kallsyms]    [k] kvm_clock_get_cycles
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_unlock
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_data_queue
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] entry_SYSCALL_64_safe_stack
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] ip_output
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] skb_clone
     0.31%  pace_http_gatew  [kernel.kallsyms]    [k] __list_del_entry_valid_or_report
     0.31%  pace_http_gatew  libc.so.6            [.] 0x000000000016e35d
     0.30%  pace_http_gatew  [kernel.kallsyms]    [k] __ip_queue_xmit
     0.29%  pace_http_gatew  pace_http_gateway    [.] pace::http::response_cache::get_copy(std::basic_string_view<char, std::char_traits<char> >, std::chrono::duration<long, std::ratio<1l, 1l> >*)
     0.29%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_queue_rcv
     0.29%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::run()
     0.28%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::validate_output_field(pace::http::header_field const&)
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] ttwu_queue_wakelist
     0.28%  pace_http_gatew  [kernel.kallsyms]    [k] raw_local_deliver
     0.27%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rearm_rto
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] loopback_xmit
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] __check_object_size
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] memset_orig
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_poll
     0.26%  pace_http_gatew  [kernel.kallsyms]    [k] __smp_call_single_queue
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_acked
     0.25%  pace_http_gatew  pace_http_gateway    [.] pace::detail::cancellation_registration::cancellation_registration(pace::cancellation_token const&, std::function<void ()>)
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] x64_sys_call
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] skb_clone_tx_timestamp
     0.25%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_wfree
     0.24%  pace_http_gatew  pace_http_gateway    [.] std::_Optional_payload_base<pace::http::(anonymous namespace)::parsed_request>::_M_reset() [clone .part.0]
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] choose_idle_cpu
     0.24%  pace_http_gatew  [kernel.kallsyms]    [k] __sys_recvfrom
     0.23%  pace_http_gatew  libc.so.6            [.] 0x000000000016b500
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] sk_filter_trim_cap
     0.23%  pace_http_gatew  [kernel.kallsyms]    [k] ip_finish_output
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] x2apic_send_IPI
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] try_to_wake_up
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_rcv_space_adjust
     0.22%  pace_http_gatew  libstdc++.so.6.0.33  [.] operator new(unsigned long)
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_current_mss
     0.22%  pace_http_gatew  [kernel.kallsyms]    [k] process_backlog
     0.21%  pace_http_gatew  libstdc++.so.6.0.33  [.] std::condition_variable::condition_variable()
     0.21%  pace_http_gatew  libc.so.6            [.] pthread_cond_destroy
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] __local_bh_enable_ip
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] __skb_datagram_iter
     0.20%  pace_http_gatew  [kernel.kallsyms]    [k] apparmor_ip_postroute
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] lock_sock_nested
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] cubictcp_cwnd_event_tx_start
     0.19%  pace_http_gatew  libc.so.6            [.] 0x000000000016b50d
     0.19%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::~response()
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] __rcu_read_lock
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] ktime_get
     0.19%  pace_http_gatew  libc.so.6            [.] 0x000000000016aac0
     0.19%  pace_http_gatew  [kernel.kallsyms]    [k] enqueue_to_backlog
     0.18%  pace_http_gatew  pace_http_gateway    [.] pace::cancellation_token::throw_if_cancelled() const
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] sock_rfree
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] _find_first_bit
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_send_delayed_ack
     0.18%  pace_http_gatew  libc.so.6            [.] pthread_mutex_unlock
     0.18%  pace_http_gatew  [kernel.kallsyms]    [k] kmem_cache_free
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] __tcp_select_window
     0.17%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::reason(unsigned int)
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] dev_hard_start_xmit
     0.17%  pace_http_gatew  pace_http_gateway    [.] pace::io_context::stopped() const
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_schedule_loss_probe
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] dst_release
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] _find_next_bit
     0.17%  pace_http_gatew  libc.so.6            [.] 0x000000000008f3a7
     0.17%  pace_http_gatew  [kernel.kallsyms]    [k] __mod_timer
     0.17%  pace_http_gatew  pace_http_gateway    [.] std::__shared_count<(__gnu_cxx::_Lock_policy)2>::operator=(std::__shared_count<(__gnu_cxx::_Lock_policy)2> const&) [clone .isra.0]
     0.17%  pace_http_gatew  pace_http_gateway    [.] bool std::operator==<char, std::char_traits<char>, std::allocator<char> >(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > const&, char const*)
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_established_options
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] skb_page_frag_refill
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::http::(anonymous namespace)::phase_deadline::~phase_deadline()
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] bpf_lsm_socket_sock_rcv_skb
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] apparmor_socket_recvmsg
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] __css_rstat_updated
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] prandom_u32_state
     0.16%  pace_http_gatew  pace_http_gateway    [.] pace::http::response::response(pace::http::response&&)
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] ip_protocol_deliver_rcu
     0.16%  pace_http_gatew  pace_http_gateway    [.] std::_Sp_counted_base<(__gnu_cxx::_Lock_policy)2>::_M_release()
     0.16%  pace_http_gatew  [kernel.kallsyms]    [k] tcp_update_pacing_rate


#
# (Tip: To see callchains in a more compact form: perf report -g folded)
#
